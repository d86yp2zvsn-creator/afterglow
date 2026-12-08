#!/usr/bin/env python3
"""Knob check: the same functions lifted twice (lift.py --only), once without and once with a lift knob
(AG_LIFT_REGLOCALS, AG_LIFT_FLAGLOCALS ...), run on the same random states and compared.

  scripts\\lift_win.cmd --work W --out kd_a --only sample:2000:1
  set AG_LIFT_REGLOCALS=6
  scripts\\lift_win.cmd --work W --out kd_b --only W\\kd_a\\only.txt
  python scripts\\knob_diff.py W\\kd_a W\\kd_b [--states 16] [--jobs 6] [--focus <file of hex addresses>]

--focus (e.g. the hot functions of a profile, lifted with --only sample:2000:1+<file>): one line per listed function,
its result and its x86 code under A and B (instructions, memory operands, calls; llvm-objdump beside --cc).

Each lift gets a test program <dir>\\kd\\kd.exe: its functions, a stub for every function it calls that is not in the
sample, and a small runtime (host/kd_rt.c in this file). Guest memory is a 64 GB window committed page by page on first
touch, each page filled from its address and the state's seed, so both programs read the same values. Per function and
state both programs hash what the knob must keep: x0-x30, SP and V0-V31 at every call, tail call, indirect call or jump,
svc, trap and the return (codegen's safe sync writes every changed register back there, x9-x15 too), NZCV at the tested
function's tail calls, indirect jumps, svc and traps (not at calls and returns), the memory at the end, a fault's code
and address. The first state whose hashes differ is traced in both programs and the first differing event printed.
A lift with AG_LIFT_CALLABI=sum leaves gen\\callabi.txt: in both programs a stub of a summarized callee then hashes only
the registers it may touch (and x30) and changes only the ones it may write. A lift with AG_LIFT_HLEDIRECT=1 leaves
gen\\hle_direct.txt: a main PLT stub then sets x16 / x17 as the real one and both programs name the call by its HLE.
With AG_LIFT_ADDRFOLD in either lift both programs fault under 16 MB and record any fault outside guest memory at one
address (KD_ADDR_FLOOR): there the folded and the plain address differ, and both are no guest memory.
Windows only. Everything this writes is the game's code: it stays in the work folder.
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import zlib

DECL = re.compile(r"^void (\w+)\(Ctx \*A64_NOESC\);$", re.M)
DEF = re.compile(r"^void (\w+)\(Ctx \*__restrict A64_NOESC c\) \{", re.M)
CHUNK = re.compile(r"code_\d{3}(_\d+)?\.c")
FLAGS = ["-O2", "-march=x86-64-v3", "-g0", "-fno-vectorize", "-fno-slp-vectorize", "-fno-unroll-loops",
         "-DA64_WRITE_TRACK", "-mfma", "-ffp-contract=off", "-mcx16", "-w"]   # (build.py's chunk flags)

RT = r'''/* knob_diff.py's runtime: one lifted function on seeded states, memory filled on first touch, stub callees */
#include "a64.h"
#include <windows.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t a; void (*f)(Ctx *); } KdFn;
extern const KdFn kd_fns[];
extern const int kd_nfns;

#define WIN (64ull << 30)
#define PAGE 4096ull
#define MAX_PAGES 8192
#define POOL 0x10000000ull            /* the pointers in states and memory point into these 16 MB */
#define POOL_SIZE (16ull << 20)
#define STACK 0x40000000ull
#define MAX_EVENTS 200000
#define RET 0xdead0000ull               /* x30 when the tested function is called */
#ifdef KD_ADDR_FLOOR                    /* (a lift with AG_LIFT_ADDRFOLD) no guest memory under 16 MB, as on the console */
#define FLOOR (16ull << 20)
#else
#define FLOOR 0ull
#endif

int hos_plt_trace_on;
#if defined(A64_WRITE_TRACK)
uint8_t a64_dirty[A64_DIRTY_PAGES];
#endif
static uint64_t seed_, pages_[MAX_PAGES], h_, events_, calls_;
static int npages_, verbose_;

static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static uint64_t value(uint64_t h) {   /* a pool pointer, a small number, 0 / -1 or anything */
    switch (h & 7) {
    case 0: case 1: case 2: case 3: case 4: return POOL + (((h >> 8) % POOL_SIZE) & ~7ull);
    case 5: return (h >> 8) & 0xff;
    case 6: return (h >> 8) & 1 ? ~0ull : 0;
    default: return mix(h);
    }
}
static void fill(uint64_t pg) {
    uint64_t *p = (uint64_t *)(A64_MEM + pg);
    for (int i = 0; i < 512; i++) p[i] = value(mix(seed_ ^ (pg + 8 * i)));
}
static LONG CALLBACK veh(EXCEPTION_POINTERS *x) {
    if (x->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t a = x->ExceptionRecord->ExceptionInformation[1] - (uint64_t)A64_MEM;
    if (a < FLOOR || a >= WIN || npages_ >= MAX_PAGES) return EXCEPTION_CONTINUE_SEARCH;
    uint64_t pg = a & ~(PAGE - 1);
    if (!VirtualAlloc(A64_MEM + pg, PAGE, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_SEARCH;
    fill(pg);
    pages_[npages_++] = pg;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void eat(const void *p, size_t n) {
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) h_ = (h_ ^ b[i]) * 0x100000001b3ull;
}
static void event_m(Ctx *c, const char *kind, uint64_t id, int flags, uint32_t mask) {   /* (mask: the x registers hashed) */
    uint8_t f[4] = {c->n, c->z, c->c, c->v};
    if (++events_ > MAX_EVENTS) RaiseException(0xE0000001u, 0, 0, NULL);   /* (a loop around calls ends the state) */
    eat(kind, strlen(kind)); eat(&id, 8);
    if (mask == ~0u) eat(c->x, sizeof c->x);
    else for (int i = 0; i < 32; i++) if (mask >> i & 1) eat(&c->x[i], 8);
    eat(c->vreg, sizeof c->vreg);
    if (flags) eat(f, 4);
    if (verbose_) {
        uint64_t hv = 0xcbf29ce484222325ull;
        const uint8_t *b = (const uint8_t *)c->vreg;
        for (size_t i = 0; i < sizeof c->vreg; i++) hv = (hv ^ b[i]) * 0x100000001b3ull;
        printf("E%llu %s %#llx", (unsigned long long)events_, kind, (unsigned long long)id);
        for (int i = 0; i < 32; i++)
            if (mask >> i & 1) printf(" %s%d=%llx", i == 31 ? "sp" : "x", i, (unsigned long long)c->x[i]);
            else printf(" %s%d=-", i == 31 ? "sp" : "x", i);
        printf(" v=%016llx", (unsigned long long)hv);
        if (flags) printf(" nzcv=%d%d%d%d", f[0], f[1], f[2], f[3]);
        printf("\n");
    }
}
static void event(Ctx *c, const char *kind, uint64_t id, int flags) { event_m(c, kind, id, flags, ~0u); }
/* a callee outside the sample: x0-x18 change (seeded), x19-x29, SP and the vector registers stay. x30 still the
   test's return address: a tail call of the tested function, which passes the flags on (codegen's tail_flags) */
void kd_stub(Ctx *c, uint64_t id, const char *kind, int flags) {
    event(c, kind, id, flags || c->x[30] == RET);
    calls_++;
    for (int i = 0; i <= 18; i++) c->x[i] = value(mix(seed_ ^ id ^ (calls_ << 8 | (uint64_t)i)));
}
/* a callee with a call summary (codegen AG_LIFT_CALLABI, gen/callabi.txt): it reads only the registers it may touch
   and changes only the ones it may write (x0-x18 of them). A tail call of the tested function is not narrowed */
void kd_stub_abi(Ctx *c, uint64_t id, uint32_t touch, uint32_t write) {
    if (c->x[30] == RET) event(c, "call", id, 1);
    else event_m(c, "call", id, 0, touch | 1u << 30);
    calls_++;
    for (int i = 0; i <= 18; i++)
        if (write >> i & 1) c->x[i] = value(mix(seed_ ^ id ^ (calls_ << 8 | (uint64_t)i)));
}

A64Fn a64_lookup(uint64_t addr) { (void)addr; return NULL; }
void a64_icall(Ctx *c, uint64_t t) { kd_stub(c, t, "icall", 0); }
void a64_ijump(Ctx *c, uint64_t t) { kd_stub(c, t, "ijump", 1); }
void a64_icall_site(Ctx *c, uint64_t t, uint64_t *site) { (void)site; kd_stub(c, t, "icall", 0); }
void a64_ijump_site(Ctx *c, uint64_t t, uint64_t *site) { (void)site; kd_stub(c, t, "ijump", 1); }
void a64_trap(Ctx *c, uint64_t pc, uint32_t insn) { event(c, "trap", pc ^ (uint64_t)insn << 40, 1); }
void a64_ret_mismatch(Ctx *c, uint64_t pc) { event(c, "retmismatch", pc, 0); }
void a64_poll(Ctx *c) { (void)c; }
void a64_svc(Ctx *c, uint32_t imm) {
    event(c, "svc", imm, 1);
    calls_++;
    for (int i = 0; i <= 7; i++) c->x[i] = value(mix(seed_ ^ imm ^ (calls_ << 8 | (uint64_t)i)));
}
void hos_trace_plt(Ctx *c, unsigned int idx) { (void)c; (void)idx; }
static void unsupported(void) { RaiseException(0xE0000002u, 0, 0, NULL); }
void **recomp_sj_push(Ctx *c, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3) {
    (void)c; (void)r0; (void)r1; (void)r2; (void)r3; unsupported(); return NULL;
}
uint64_t recomp_sj_target(void **slot) { (void)slot; unsupported(); return 0; }
void recomp_sj_pop(void **slot) { (void)slot; }
__attribute__((returns_twice)) int recomp_sj_setjmp(void **buf) { (void)buf; unsupported(); return 0; }
void **recomp_v8_push(Ctx *c, uint64_t r, uint64_t sp, uint64_t fp) { (void)c; (void)r; (void)sp; (void)fp; unsupported(); return NULL; }
void recomp_v8_pop(void **slot) { (void)slot; }
void recomp_unhandled(GuestContext *c, uint32_t insn, uint64_t pc) { a64_trap(c, pc, insn); }
void recomp_ic_ivau(GuestContext *c, uint64_t address, int v) { (void)c; (void)address; (void)v; }
void recomp_barrier(void) {}
uint64_t recomp_cntpct(GuestContext *c) { (void)c; return 0x123456789ull + calls_; }
static uint64_t load_n(uint64_t a, uint32_t size) {
    switch (size) {
    case 1: return *(uint8_t *)A64_PTR(a);
    case 2: return *(uint16_t *)A64_PTR(a);
    case 4: return *(uint32_t *)A64_PTR(a);
    default: return *(uint64_t *)A64_PTR(a);
    }
}
static void store_n(uint64_t a, uint32_t size, uint64_t v) {
    switch (size) {
    case 1: *(uint8_t *)A64_PTR(a) = (uint8_t)v; break;
    case 2: *(uint16_t *)A64_PTR(a) = (uint16_t)v; break;
    case 4: *(uint32_t *)A64_PTR(a) = (uint32_t)v; break;
    default: *(uint64_t *)A64_PTR(a) = v;
    }
}
uint64_t recomp_ldxr(GuestContext *c, uint64_t addr, uint32_t size) {
    uint64_t v = load_n(addr, size);
    c->excl_addr = addr; c->excl_size = size; c->excl_lo = v; c->excl_valid = 1;
    return v;
}
uint32_t recomp_stxr(GuestContext *c, uint64_t addr, uint32_t size, uint64_t value) {
    int ok = c->excl_valid && c->excl_addr == addr && c->excl_size == size && load_n(addr, size) == c->excl_lo;
    if (ok) store_n(addr, size, value);
    c->excl_valid = 0;
    return ok ? 0 : 1;
}
void recomp_ldxp(GuestContext *c, uint64_t addr, uint32_t size, uint64_t *lo, uint64_t *hi) {
    if (size == 4) { uint64_t v = load_n(addr, 8); *lo = (uint32_t)v; *hi = v >> 32; }
    else { *lo = load_n(addr, 8); *hi = load_n(addr + 8, 8); }
    c->excl_addr = addr; c->excl_size = 2 * size; c->excl_lo = *lo; c->excl_hi = *hi; c->excl_valid = 1;
}
uint32_t recomp_stxp(GuestContext *c, uint64_t addr, uint32_t size, uint64_t lo, uint64_t hi) {
    int ok = c->excl_valid && c->excl_addr == addr && c->excl_size == 2 * size;
    if (ok && size == 4) store_n(addr, 8, (lo & 0xFFFFFFFFu) | hi << 32);
    else if (ok) { store_n(addr, 8, lo); store_n(addr + 8, 8, hi); }
    c->excl_valid = 0;
    return ok ? 0 : 1;
}
void recomp_clrex(GuestContext *c) { c->excl_valid = 0; }

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}
static DWORD code_;
static uint64_t addr_;
static int filter(EXCEPTION_POINTERS *x) {
    code_ = x->ExceptionRecord->ExceptionCode;
    addr_ = code_ == EXCEPTION_ACCESS_VIOLATION ? x->ExceptionRecord->ExceptionInformation[1] - (uint64_t)A64_MEM : 0;
#ifdef KD_ADDR_FLOOR   /* (outside guest memory the two lifts fault at different host addresses: one value) */
    if (code_ == EXCEPTION_ACCESS_VIOLATION && (addr_ < FLOOR || addr_ >= WIN)) addr_ = ~0ull;
#endif
    return EXCEPTION_EXECUTE_HANDLER;
}
static void run_state(const KdFn *fn, int s, uint64_t seed) {
    for (int i = 0; i < npages_; i++) VirtualFree(A64_MEM + pages_[i], PAGE, MEM_DECOMMIT);
    npages_ = 0;
    seed_ = mix(seed ^ fn->a ^ (uint64_t)s << 48);
    h_ = 0xcbf29ce484222325ull; events_ = calls_ = 0; code_ = 0; addr_ = 0;
    Ctx c;
    memset(&c, 0, sizeof c);
    for (int i = 0; i < 31; i++) c.x[i] = value(mix(seed_ ^ (0x100u + i)));
    c.x[31] = STACK - 16 * (mix(seed_ ^ 0x200) % 64);
    c.x[29] = c.x[31] + 0x40;
    c.x[30] = RET;
    uint64_t f = mix(seed_ ^ 0x300);
    c.n = f & 1; c.z = f >> 1 & 1; c.c = f >> 2 & 1; c.v = f >> 3 & 1;
    for (int i = 0; i < 32; i++) c.vreg[i][0] = mix(seed_ ^ (0x400u + 2 * i)), c.vreg[i][1] = mix(seed_ ^ (0x401u + 2 * i));
    c.tpidr_el0 = POOL + 0x1000;
    c.tpidrro_el0 = POOL + 0x2000;
    __try {
        fn->f(&c);
    } __except (filter(GetExceptionInformation())) {
        if (code_ == EXCEPTION_STACK_OVERFLOW) _resetstkoflw();
    }
    if (code_) { eat(&code_, 4); eat(&addr_, 8); }
    else event(&c, "return", 0, 0);
    qsort(pages_, npages_, 8, cmp_u64);
    for (int i = 0; i < npages_; i++) { eat(&pages_[i], 8); eat(A64_MEM + pages_[i], PAGE); }
    if (code_) printf("S %d fault:%lx:%llx %016llx events %llu pages %d\n", s, (unsigned long)code_,
                      (unsigned long long)addr_, (unsigned long long)h_, (unsigned long long)events_, npages_);
    else printf("S %d ret %016llx events %llu pages %d\n", s, (unsigned long long)h_, (unsigned long long)events_, npages_);
    fflush(stdout);
}

static int argc_;
static char **argv_;
static DWORD WINAPI body(void *p) {
    (void)p;
    if (argc_ >= 2 && !strcmp(argv_[1], "list")) {
        for (int i = 0; i < kd_nfns; i++) printf("%d %llx\n", i, (unsigned long long)kd_fns[i].a);
        return 0;
    }
    if (argc_ < 5) { fprintf(stderr, "kd run|trace <function index> <states | state> <seed>\n"); return 2; }
    int idx = atoi(argv_[2]), n = atoi(argv_[3]);
    uint64_t seed = strtoull(argv_[4], NULL, 0);
    if (idx < 0 || idx >= kd_nfns) return 2;
    if (!VirtualAlloc(A64_MEM, WIN, MEM_RESERVE, PAGE_NOACCESS)) { fprintf(stderr, "no guest window\n"); return 2; }
    AddVectoredExceptionHandler(1, veh);
    if (!strcmp(argv_[1], "trace")) { verbose_ = 1; run_state(&kd_fns[idx], n, seed); }
    else for (int s = 0; s < n; s++) run_state(&kd_fns[idx], s, seed);
    return 0;
}
int main(int argc, char **argv) {
    argc_ = argc, argv_ = argv;
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    HANDLE t = CreateThread(NULL, 256u << 20, body, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    DWORD rc = 2;
    WaitForSingleObject(t, INFINITE);
    GetExitCodeThread(t, &rc);
    return (int)rc;
}
'''


def stub_id(name):
    return int(name[2:], 16) if re.fullmatch(r"f_[0-9a-f]{8}", name) else 0x100000000 | zlib.crc32(name.encode())


def chunks(d):
    g = os.path.join(d, "gen")
    return sorted(os.path.join(g, f) for f in os.listdir(g) if CHUNK.fullmatch(f))


def scan(d):
    decl, defs = set(), set()
    for f in chunks(d):
        with open(f, encoding="utf-8") as fh:
            t = fh.read()
        decl.update(DECL.findall(t))
        defs.update(DEF.findall(t))
    return decl, defs


def bodies(d):
    """name -> the C of each lifted function (to its next definition)"""
    out = {}
    for f in chunks(d):
        with open(f, encoding="utf-8") as fh:
            t = fh.read()
        ms = list(DEF.finditer(t))
        for m, n in zip(ms, ms[1:] + [None]):
            out[m.group(1)] = t[m.start():n.start() if n else len(t)]
    return out


def only(d):
    return addrs(os.path.join(d, "only.txt"))


def addrs(path):
    with open(path) as f:
        return [int(w, 16) for line in f for w in line.split("#")[0].split()]


INSN = re.compile(r"^\s+[0-9a-f]+:\s+(\S+)(.*)$")


def x86_stats(d, names, cc):
    """name -> (instructions, with a memory operand (not lea), calls) of its code in <d>/kd/<chunk>.o"""
    tool = os.path.join(os.path.dirname(cc), "llvm-objdump.exe")
    tool = tool if os.path.exists(tool) else shutil.which("llvm-objdump") or "llvm-objdump"
    where = {}
    for f in chunks(d):
        with open(f, encoding="utf-8") as fh:
            for n in DEF.findall(fh.read()):
                if n in names:
                    where.setdefault(os.path.join(d, "kd", os.path.splitext(os.path.basename(f))[0] + ".o"), []).append(n)
    batches = [(o, set(ns[k:k + 200])) for o, ns in where.items() for k in range(0, len(ns), 200)]   # (command line)
    out = {}
    for o, ns in batches:
        r = subprocess.run([tool, "-d", "--no-show-raw-insn", "--disassemble-symbols=" + ",".join(sorted(ns)), o],
                           capture_output=True, text=True)
        cur = None
        for line in r.stdout.splitlines():
            m = re.match(r"^[0-9a-f]+ <(\w+)>:", line)
            if m:
                cur = m.group(1) if m.group(1) in ns else None
                if cur:
                    out[cur] = [0, 0, 0]
                continue
            m = INSN.match(line)
            if cur and m:
                s = out[cur]
                s[0] += 1
                s[1] += not m.group(1).startswith("lea") and ("(%" in m.group(2) or "[" in m.group(2))
                s[2] += m.group(1).startswith("call")
    return out


def model(dirs):
    """(call summaries {addr: (touch, write)}, HLE stubs {addr: (slot or None, target or None, name)}) from the lifts
    whose lift_knobs.txt has the knob (codegen.write_notes; an older file of a lift without it is not read)"""
    abi, hle = {}, {}
    for d in dirs:
        gen = os.path.join(d, "gen")
        with open(os.path.join(gen, "lift_knobs.txt")) as f:
            knobs = f.read()
        for name, on, out in (("callabi.txt", "call ABI sum", abi), ("hle_direct.txt", "HLE direct on", hle)):
            if on not in knobs or not os.path.exists(os.path.join(gen, name)):
                continue
            with open(os.path.join(gen, name)) as f:
                for line in f:
                    w = line.split("#")[0].split()
                    if name == "callabi.txt" and len(w) == 3:
                        out[int(w[0], 16)] = (int(w[1], 16), int(w[2], 16))
                    elif len(w) == 4:
                        out[int(w[0], 16)] = tuple(None if v == "-" else int(v, 16) for v in w[1:3]) + (w[3],)
    return abi, hle


def stub_c(name, abi, hle):
    """the C of a callee outside the sample"""
    m = re.fullmatch(r"f_([0-9a-f]{8})", name)
    a = int(m.group(1), 16) if m else None
    if a in hle:   # (the main PLT stub or the f_ wrapper of an HLE: named by the HLE, as the direct call is)
        slot, t, hook = hle[a]
        pre = "c->x[16] = %#xull; c->x[17] = %#xull; " % (slot, t) if slot is not None else ""
        return "void %s(Ctx *A64_NOESC c) { %skd_stub(c, %#xull, \"call\", 0); }\n" % (name, pre, stub_id(hook))
    if a in abi:
        return "void %s(Ctx *A64_NOESC c) { kd_stub_abi(c, %#xull, %#xu, %#xu); }\n" % (name, stub_id(name), abi[a][0], abi[a][1])
    return "void %s(Ctx *A64_NOESC c) { kd_stub(c, %#xull, \"call\", 0); }\n" % (name, stub_id(name))


def addr_floor(dirs):
    """(AG_LIFT_ADDRFOLD in either lift: the harness's KD_ADDR_FLOOR)"""
    for d in dirs:
        with open(os.path.join(d, "gen", "lift_knobs.txt")) as f:
            if "address fold on" in f.read():
                return True
    return False


def write_harness(d, tested, decl, defs, abi=None, hle=None, floor=False):
    kd = os.path.join(d, "kd")
    os.makedirs(kd, exist_ok=True)
    with open(os.path.join(kd, "kd_rt.c"), "w", newline="\n") as f:
        f.write(("#define KD_ADDR_FLOOR 1\n" if floor else "") + RT)
    with open(os.path.join(kd, "kd_stubs.c"), "w", newline="\n") as f:
        f.write('#include "a64.h"\nvoid kd_stub(Ctx *c, uint64_t id, const char *kind, int flags);\n'
                "void kd_stub_abi(Ctx *c, uint64_t id, uint32_t touch, uint32_t write);\n")
        for name in sorted(decl - defs):
            f.write(stub_c(name, abi or {}, hle or {}))
    with open(os.path.join(kd, "kd_fns.c"), "w", newline="\n") as f:
        f.write('#include "a64.h"\n')
        f.write("".join("void f_%08x(Ctx *A64_NOESC);\n" % e for e in tested))
        f.write("typedef struct { uint64_t a; void (*f)(Ctx *); } KdFn;\nconst KdFn kd_fns[] = {\n")
        f.write("".join("    {%#xull, f_%08x},\n" % (e, e) for e in tested))
        f.write("};\nconst int kd_nfns = %d;\n" % len(tested))
    return kd


def build(d, kd, cc, jobs):
    gen = os.path.join(d, "gen")
    srcs = [(s, FLAGS) for s in chunks(d)] + [(os.path.join(gen, "a64_suyu.c"), FLAGS)] + \
        [(os.path.join(kd, n), FLAGS + ["-fms-extensions"]) for n in ("kd_rt.c", "kd_stubs.c", "kd_fns.c")]
    objs = []

    def one(item):
        s, fl = item
        o = os.path.join(kd, os.path.splitext(os.path.basename(s))[0] + ".o")
        r = subprocess.run([cc] + fl + ["-I" + gen, "-c", s, "-o", o], capture_output=True, text=True)
        return o, s, r
    with concurrent.futures.ThreadPoolExecutor(jobs) as ex:
        for o, s, r in ex.map(one, srcs):
            if r.returncode:
                raise SystemExit("compile %s:\n%s" % (s, r.stderr[-4000:]))
            objs.append(o)
    exe = os.path.join(kd, "kd.exe")
    rt = subprocess.run([cc, "--rtlib=compiler-rt", "-print-libgcc-file-name"], capture_output=True, text=True)
    rt = [rt.stdout.strip()] if rt.returncode == 0 and os.path.exists(rt.stdout.strip()) else []   # (__cpu_model)
    r = subprocess.run([cc] + objs + rt + ["-o", exe], capture_output=True, text=True)
    if r.returncode:
        raise SystemExit("link %s:\n%s" % (exe, r.stderr[-4000:]))
    return exe


def run(exe, args, timeout):
    try:
        r = subprocess.run([exe] + [str(a) for a in args], capture_output=True, text=True, timeout=timeout)
        return r.returncode, r.stdout
    except subprocess.TimeoutExpired:
        return "timeout", ""


def first_diff(exes, i, s, seed, timeout):
    outs = [run(e, ["trace", i, s, seed], timeout)[1].splitlines() for e in exes]
    for k, (a, b) in enumerate(zip(*outs)):
        if a != b:
            return "event %d:\n  A %s\n  B %s" % (k + 1, a[:900], b[:900])
    return "traces: A %d lines, B %d lines" % (len(outs[0]), len(outs[1]))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("a", help="lift.py --only folder without the knob")
    p.add_argument("b", help="the same functions with the knob")
    p.add_argument("--states", type=int, default=16)
    p.add_argument("--seed", type=lambda v: int(v, 0), default=1)
    p.add_argument("--jobs", type=int, default=6)
    p.add_argument("--timeout", type=float, default=30)
    p.add_argument("--cc", default=os.environ.get("CC") or shutil.which("clang") or "clang")
    p.add_argument("--no-build", action="store_true", help="use the kd.exe files built before")
    p.add_argument("--focus", help="a file of hex addresses: one result line and x86 code size each")
    p.add_argument("--x86", action="store_true", help="also the x86 code size of all functions whose C changed, summed")
    a = p.parse_args()
    if only(a.a) != only(a.b):
        raise SystemExit("the two folders lifted different functions (only.txt)")
    scans = [scan(d) for d in (a.a, a.b)]
    tested = [e for e in only(a.a) if all("f_%08x" % e in s[1] for s in scans)]
    print("knob_diff: %d functions (%d in only.txt), %d states each" % (len(tested), len(only(a.a)), a.states))
    for d in (a.a, a.b):
        with open(os.path.join(d, "gen", "lift_knobs.txt")) as f:
            print("  %s: %s" % (d, f.read().strip()))
    ba, bb = bodies(a.a), bodies(a.b)
    changed = sum(1 for e in tested if ba.get("f_%08x" % e) != bb.get("f_%08x" % e))
    print("  the knob changed the C of %d of the %d functions%s" % (changed, len(tested), "" if changed else ": nothing to test"))
    abi, hle = model((a.a, a.b))
    floor = addr_floor((a.a, a.b))
    if floor:
        print("  address fold in a lift: both programs fault under 16 MB and outside guest memory at one address")
    if abi or hle:
        print("  stubs in both programs: %d call summaries, %d HLE stubs (gen\\callabi.txt, gen\\hle_direct.txt)"
              % (len(abi), len(hle)))
    exes = []
    for d, (decl, defs) in zip((a.a, a.b), scans):
        kd = write_harness(d, tested, decl, defs, abi, hle, floor)
        exes.append(os.path.join(kd, "kd.exe") if a.no_build else build(d, kd, a.cc, a.jobs))

    def check(i):
        ra, oa = run(exes[0], ["run", i, a.states, a.seed], a.timeout)
        rb, ob = run(exes[1], ["run", i, a.states, a.seed], a.timeout)
        return i, ra, oa, rb, ob
    stats = {"same": 0, "differ": 0, "timeout": 0, "crash": 0, "ret": 0, "fault": 0, "events": 0}
    bad = []
    result = {}
    with concurrent.futures.ThreadPoolExecutor(a.jobs) as ex:
        for i, ra, oa, rb, ob in ex.map(check, range(len(tested))):
            if ra == "timeout" or rb == "timeout":
                stats["timeout"] += 1
                result[i] = "timed out"
                if ra != rb:
                    bad.append((i, None, "only one program timed out (A %s, B %s)" % (ra, rb)))
                continue
            la, lb = oa.splitlines(), ob.splitlines()
            if ra or rb or len(la) != a.states:
                stats["crash"] += 1
                result[i] = "program failed"
                if (ra, la) != (rb, lb):
                    bad.append((i, None, "exit A %s B %s, %d / %d lines" % (ra, rb, len(la), len(lb))))
                continue
            rets = 0
            for s, (x, y) in enumerate(zip(la, lb)):
                f = x.split()
                stats["ret" if f[2] == "ret" else "fault"] += 1
                rets += f[2] == "ret"
                stats["events"] += int(f[5])
                if x != y:
                    bad.append((i, s, "A %s\n  B %s" % (x, y)))
                    break
            stats["differ" if bad and bad[-1][0] == i else "same"] += 1
            result[i] = "DIFFER" if bad and bad[-1][0] == i else "same (%d of %d states returned)" % (rets, a.states)
    n = len(tested)
    print("knob_diff: %d functions the same, %d differ, %d timed out, %d programs failed; states: %d returned, %d "
          "faulted, %.1f events a state" % (stats["same"], stats["differ"], stats["timeout"], stats["crash"],
                                           stats["ret"], stats["fault"],
                                           stats["events"] / max(1, stats["ret"] + stats["fault"])))
    if a.focus:
        want = addrs(a.focus)
        names = {"f_%08x" % e for e in want}
        xs = [x86_stats(d, names, a.cc) for d in (a.a, a.b)]
        idx = {e: i for i, e in enumerate(tested)}
        for e in want:
            n = "f_%08x" % e
            if e not in idx:
                print("focus %s: not tested (%s)" % (n, "not in only.txt" if e not in only(a.a) else "not lifted in both"))
                continue
            sa_, sb_ = xs[0].get(n), xs[1].get(n)
            size = lambda s: "%d insns, %d with memory, %d calls" % tuple(s) if s else "?"
            print("focus %s: C %s, %s; x86 A %s; B %s" % (n, "changed" if ba.get(n) != bb.get(n) else "unchanged",
                                                         result.get(idx[e], "?"), size(sa_), size(sb_)))
        n = len(tested)
    if a.x86:
        names = {"f_%08x" % e for e in tested if ba.get("f_%08x" % e) != bb.get("f_%08x" % e)}
        xs = [x86_stats(d, names, a.cc) for d in (a.a, a.b)]
        both = sorted(names & set(xs[0]) & set(xs[1]))
        tot = [[sum(x[nm][k] for nm in both) for k in range(3)] for x in xs]
        print("x86 of the %d functions whose C changed: A %d insns, %d with memory, %d calls; B %d insns, %d with memory, "
              "%d calls" % tuple([len(both)] + tot[0] + tot[1]))
    for i, s, what in bad[:20]:
        print("DIFF f_%08x state %s: %s" % (tested[i], s, what))
        if s is not None:
            print("  " + first_diff(exes, i, s, a.seed, a.timeout))
    if not n:
        raise SystemExit("knob_diff: nothing to compare")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
