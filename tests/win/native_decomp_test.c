/* host/hos_decomp.c (HOS_NATIVE_DECOMP) against the lifted OodleLZ_Decompress, main f_8030ad90, without the game.
   tests/win/native_decomp.py copies f_8030ad90 and every function it reaches out of a lift into the work folder and
   builds this with them, host/hos_decomp.c and ooz (host/win/hos_kraken.cpp). The guest image is mapped where the game
   has it; each input is decoded into guest memory two ways:
     lifted  f_8030ad90 itself
     hooked  the lift's wrapper for scripts/hooks/speed.txt's two lines (hos_oodle_before, f_8030ad90, hos_oodle_after),
             under this process's HOS_NATIVE_DECOMP
   with the arguments of the game's two call shapes:
     whole   the whole stream in one call, as f_80307360 passes it (no window base, no callback, decoder memory given,
             thread phase 3)
     step    one call per 256 KiB block, as the streaming read f_80308840 passes it (rawBuf at the block, no decoder
             memory; every multi-block stream of the RomFS restarts its window at each block)
   Return values, outputs and the 64 KiB after rawBuf are compared, and each way is timed.

     native_decomp_test <image.bin> <image base> <list> [whole|step|both]

   <list>: lines "dcx <path>" (a DCX KRAK file) or "ndc <path>" (a call a verify run captured with
   HOS_NATIVE_DECOMP_CAPTURE: the lifted output must also match the captured hash).
   Exit 0: everything identical; 1: a difference; 2: setup or a fault; 3: the lifted code called a function the copy
   does not have ("MISSING <address>" on stdout: native_decomp.py adds it and builds again). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- the lift's runtime, as far as f_8030ad90's functions need it ------------------------------------------------- */
typedef struct { uint64_t a; A64Fn f; } NdFn;
extern const NdFn nd_fns[];
extern const int nd_nfns;
void f_8030ad90(Ctx *A64_NOESC c);
int hos_oodle_before(Ctx *A64_NOESC c);
void hos_oodle_after(Ctx *A64_NOESC c);
void hos_decomp_log_now(void);

int hos_plt_trace_on;
#if defined(A64_WRITE_TRACK)
uint8_t a64_dirty[A64_DIRTY_PAGES];
#endif
static uint64_t missing_, fault_at_;
static const char *fault_what_;
enum { EX_MISSING = 0xE0000003, EX_FAULT = 0xE0000004 };

static void stop(const char *what, uint64_t at, DWORD code) {
    fault_what_ = what, fault_at_ = at;
    RaiseException(code, 0, 0, NULL);
}
A64Fn a64_lookup(uint64_t addr) {
    int lo = 0, hi = nd_nfns - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2;
        if (nd_fns[mid].a == addr) return nd_fns[mid].f;
        if (nd_fns[mid].a < addr) lo = mid + 1;
        else hi = mid - 1;
    }
    return NULL;
}
/* Oodle's allocator: a call without decoder memory (the step calls) takes it from the plugin table's MallocAligned
   and gives it back with Free. In this build the table (main, .data) still holds Oodle's defaults, the sdk's
   aligned_alloc / free, which need the OS layer: here a bump heap, emptied before each call, stands in for them. */
#define OODLE_PLUGINS 0x85a3c4b8ull   /* MallocAligned, Free, Printf, DisplayAssertion, RunJob, WaitJob */
#define HEAP 0x340000000ull
#define HEAP_SIZE (64ull << 20)
static uint64_t heap_next_, heap_allocs_;
static void nd_malloc(Ctx *A64_NOESC c) {   /* (size x0, alignment w1) */
    const uint64_t align = (uint32_t)c->x[1] > 16 ? (uint32_t)c->x[1] : 16, at = (heap_next_ + align - 1) & ~(align - 1);
    if (at + c->x[0] > HEAP + HEAP_SIZE) {
        c->x[0] = 0;
        return;
    }
    heap_next_ = at + c->x[0], heap_allocs_++;
    c->x[0] = at;
}
static void nd_free(Ctx *A64_NOESC c) { (void)c; }
static A64Fn find(uint64_t t) {
    if (t == G64(OODLE_PLUGINS)) return nd_malloc;
    if (t == G64(OODLE_PLUGINS + 8)) return nd_free;
    A64Fn f = a64_lookup(t & 0x00FFFFFFFFFFFFFFULL);
    if (!f) missing_ = t, stop("call", t, EX_MISSING);
    return f;
}
void a64_icall(Ctx *c, uint64_t t) { find(t)(c); }
void a64_ijump(Ctx *c, uint64_t t) { find(t)(c); }
/* (as the lift's runtime: the site keeps its first target, the function as an offset from a64_lookup) */
void a64_icall_site(Ctx *c, uint64_t t, uint64_t *site) {
    A64Fn f = find(t);
    if (!site[0]) site[0] = t << 32 | (uint32_t)(int32_t)((intptr_t)f - (intptr_t)&a64_lookup);
    f(c);
}
void a64_ijump_site(Ctx *c, uint64_t t, uint64_t *site) { a64_icall_site(c, t, site); }
void a64_svc(Ctx *c, uint32_t imm) { (void)c; stop("svc", imm, EX_FAULT); }
void a64_trap(Ctx *c, uint64_t pc, uint32_t insn) { (void)c; (void)insn; stop("trap", pc, EX_FAULT); }
void a64_ret_mismatch(Ctx *c, uint64_t pc) { (void)c; (void)pc; }
void a64_poll(Ctx *c) { (void)c; }
void hos_trace_plt(Ctx *c, unsigned int idx) { (void)c; (void)idx; }
void **recomp_sj_push(Ctx *c, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3) {
    (void)c; (void)r0; (void)r1; (void)r2; (void)r3; stop("setjmp", 0, EX_FAULT); return NULL;
}
uint64_t recomp_sj_target(void **slot) { (void)slot; stop("setjmp", 0, EX_FAULT); return 0; }
void recomp_sj_pop(void **slot) { (void)slot; }
int recomp_sj_setjmp(void **buf) { (void)buf; stop("setjmp", 0, EX_FAULT); return 0; }
void **recomp_v8_push(Ctx *c, uint64_t a, uint64_t sp, uint64_t fp) {
    (void)c; (void)a; (void)sp; (void)fp; stop("setjmp", 0, EX_FAULT); return NULL;
}
void recomp_v8_pop(void **slot) { (void)slot; }

/* ---- what host/hos_decomp.c takes from the host ------------------------------------------------------------------- */
void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}
static double qpf_;
int64_t hos_now_ns(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * qpf_);
}
void hos_mark_written(const void *p, size_t n) {
#if defined(A64_WRITE_TRACK)
    const uint64_t a = (uint64_t)((const uint8_t *)p - A64_MEM);
    for (uint64_t pg = a >> 12; n && pg <= (a + n - 1) >> 12; pg++) a64_dirty[pg & (A64_DIRTY_PAGES - 1)] = 1;
#else
    (void)p; (void)n;
#endif
}

/* ---- guest memory ------------------------------------------------------------------------------------------------- */
#define STACK 0x300000000ull     /* 1 MB */
#define TLS 0x310000000ull       /* 64 KB */
#define DECMEM 0x320000000ull    /* the whole call's decoder memory */
#define DECMEM_SIZE (16ull << 20)
#define COMP 0x400000000ull
#define RAW 0x600000000ull
#define GUARD (64u << 10)
#define BLOCK 0x40000u

static void *commit(uint64_t guest, uint64_t size) {
    void *want = A64_PTR(guest), *at = VirtualAlloc(want, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return at == want ? at : NULL;
}
static void release(uint64_t guest) { VirtualFree(A64_PTR(guest), 0, MEM_RELEASE); }

static int map_image(const char *path, uint64_t base) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    size_t size = (size_t)_ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    uint8_t *at = commit(base, size);
    size_t got = at ? fread(at, 1, size, f) : 0;
    fclose(f);
    return got == size;   /* (writable: the decoder keeps a few globals) */
}

/* ---- one call ----------------------------------------------------------------------------------------------------- */
static Ctx ctx_;
static int64_t call_ns_;

/* OodleLZ_Decompress(comp, comp_len, raw, raw_len, fuzzSafe 0, checkCRC 0, verbosity 0, decBufBase 0, decBufSize 0,
   callback 0, user 0, decoder memory, its size, thread phase 3) through fn: x0, or -1 after a fault (printed) */
static int64_t oodle(A64Fn fn, uint64_t comp, uint64_t comp_len, uint64_t raw, uint64_t raw_len, uint64_t mem,
                     uint64_t mem_size) {
    Ctx *c = &ctx_;
    memset(c->x, 0, sizeof c->x);
    c->x[0] = comp, c->x[1] = comp_len, c->x[2] = raw, c->x[3] = raw_len;
    c->x[30] = 0x8030b6a0ull;   /* (a return address in main; the lifted code returns through C) */
    const uint64_t sp = STACK + (1u << 20) - 0x400;
    c->x[31] = sp;
    uint64_t *args = (uint64_t *)A64_PTR(sp);
    memset(args, 0, 48);
    args[3] = mem, args[4] = mem_size;
    *(uint32_t *)&args[5] = 3;
    c->tpidr_el0 = TLS, c->tpidrro_el0 = TLS + 0x8000;
    heap_next_ = HEAP;
    const int64_t t0 = hos_now_ns();
    int ok = 1;
    __try {
        fn(c);
    } __except (GetExceptionCode() == EX_MISSING || GetExceptionCode() == EX_FAULT ||
                        GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                         : EXCEPTION_CONTINUE_SEARCH) {
        ok = 0;
    }
    call_ns_ = hos_now_ns() - t0;
    if (!ok && missing_) {
        printf("MISSING %#llx\n", (unsigned long long)missing_);
        fflush(stdout);
        ExitProcess(3);
    }
    if (!ok) {
        printf("FAULT %s %#llx in a call (comp %llu, raw %llu)\n", fault_what_ ? fault_what_ : "access violation",
               (unsigned long long)fault_at_, (unsigned long long)comp_len, (unsigned long long)raw_len);
        fault_what_ = NULL;
        return -1;
    }
    return (int64_t)c->x[0];
}
static void hooked(Ctx *A64_NOESC c) {   /* (lifter/addr_hooks.py wrap_emit: BEFORE and AFTER around the body) */
    if (hos_oodle_before(c)) return;
    f_8030ad90(c);
    hos_oodle_after(c);
}

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* ---- the inputs --------------------------------------------------------------------------------------------------- */
typedef struct {
    uint8_t *file;
    const uint8_t *comp;
    uint64_t comp_len, raw_len, want_ret, want_hash;
    int have_want;
} Input;

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }

static int load(const char *kind, const char *path, Input *in) {
    memset(in, 0, sizeof *in);
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    uint64_t size = (uint64_t)_ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    in->file = (uint8_t *)malloc(size ? size : 1);
    const int got = in->file && fread(in->file, 1, size, f) == size;
    fclose(f);
    if (!got) return 0;
    const uint8_t *d = in->file;
    if (!strcmp(kind, "dcx")) {
        if (size < 0x4c || memcmp(d, "DCX\0", 4) || memcmp(d + 0x18, "DCS\0", 4) || memcmp(d + 0x28, "KRAK", 4))
            return 0;
        const uint32_t at = be32(d + 0x14);
        if (at < 8 || at > size || memcmp(d + at - 8, "DCA\0", 4)) return 0;
        in->raw_len = be32(d + 0x1c), in->comp_len = be32(d + 0x20), in->comp = d + at;
        return in->comp_len <= size - at;
    }
    uint64_t h[4];
    if (size < 36 || memcmp(d, "NDC1", 4)) return 0;
    memcpy(h, d + 4, sizeof h);
    in->comp_len = h[0], in->raw_len = h[1], in->want_ret = h[2], in->want_hash = h[3], in->have_want = 1;
    in->comp = d + 36;
    return in->comp_len == size - 36;
}

/* the 256 KiB blocks: compressed offset and size of each (header, quantum header, payload; as ooz reads them) */
static int blocks(const Input *in, uint64_t *off, uint64_t *len, int max) {
    uint64_t pos = 0, got = 0;
    int n = 0;
    while (got < in->raw_len) {
        if (n >= max || pos + 2 > in->comp_len) return -1;
        const uint8_t *b = in->comp + pos;
        if ((b[0] & 0x0F) != 0x0C || (b[1] & 0x7F) != 6) return -1;
        const uint64_t raw = in->raw_len - got < BLOCK ? in->raw_len - got : BLOCK;
        uint64_t size;
        if (b[0] >> 6 & 1) {
            size = 2 + raw;
        } else {
            if (pos + 5 > in->comp_len) return -1;
            const uint32_t v = (uint32_t)b[2] << 16 | b[3] << 8 | b[4];
            if ((v & 0x3FFFF) != 0x3FFFF) size = 2 + ((b[1] >> 7) ? 6 : 3) + (v & 0x3FFFF) + 1;
            else if (v >> 18 == 1) size = 2 + 4;
            else return -1;
        }
        if (n && !(b[0] >> 7)) return -2;   /* (a block that needs the one before: no step calls for it) */
        off[n] = pos, len[n] = size, n++;
        pos += size, got += raw;
    }
    return pos == in->comp_len ? n : -1;
}

/* ---- the comparisons ---------------------------------------------------------------------------------------------- */
typedef struct {
    uint64_t inputs, calls, bytes, same, differ, lifted_failed, lifted_ns, hooked_ns, hash_ok, hash_bad, skipped;
} Tally;
static Tally whole_, step_;
static int shown_;

static void fill(uint8_t *p, size_t n, uint8_t v) { memset(p, v, n); }
static int guard_ok(const uint8_t *p) {
    for (uint32_t i = 0; i < GUARD; i++)
        if (p[i] != 0xA5) return 0;
    return 1;
}
static void differ(const char *path, const char *way, const char *what, uint64_t a, uint64_t b) {
    if (shown_++ < 20)
        printf("DIFF %s (%s): %s %llu / %llu\n", path, way, what, (unsigned long long)a, (unsigned long long)b);
}

/* one way (whole or step) of one input: lifted into RAW, kept in ref; hooked into RAW again; compared */
static void compare(const char *path, const Input *in, int step, uint8_t *ref, Tally *t) {
    static uint64_t off[4096], len[4096];
    const char *way = step ? "step" : "whole";
    int n = 1;
    if (step) {
        n = blocks(in, off, len, 4096);
        if (n < 0) {
            t->skipped++;
            if (n == -1) differ(path, way, "blocks not readable", 0, 0);
            return;
        }
    }
    uint8_t *raw = (uint8_t *)A64_PTR(RAW);
    uint64_t ret_l = 0, ret_h = 0, ns_l = 0, ns_h = 0;
    int ok_l = 1, ok_h = 1;
    for (int pass = 0; pass < 2; pass++) {
        fill(raw, in->raw_len, pass ? 0x3C : 0xCD);
        fill(raw + in->raw_len, GUARD, 0xA5);
        A64Fn fn = pass ? hooked : f_8030ad90;
        uint64_t *ret = pass ? &ret_h : &ret_l, *ns = pass ? &ns_h : &ns_l;
        int *ok = pass ? &ok_h : &ok_l;
        for (int k = 0; k < n; k++) {
            const uint64_t at = step ? (uint64_t)k * BLOCK : 0;
            const uint64_t raw_n = step ? (in->raw_len - at < BLOCK ? in->raw_len - at : BLOCK) : in->raw_len;
            const int64_t r = step ? oodle(fn, COMP + off[k], len[k], RAW + at, raw_n, 0, 0)
                                   : oodle(fn, COMP, in->comp_len, RAW, in->raw_len, DECMEM, DECMEM_SIZE);
            *ns += (uint64_t)call_ns_;
            if (r != (int64_t)raw_n) *ok = 0;
            *ret += r > 0 ? (uint64_t)r : 0;
        }
        if (!guard_ok(raw + in->raw_len)) differ(path, way, pass ? "hooked wrote past rawBuf" : "lifted wrote past rawBuf", 0, 0), t->differ++;
        if (!pass) memcpy(ref, raw, in->raw_len);
    }
    t->inputs++, t->calls += (uint64_t)n, t->lifted_ns += ns_l, t->hooked_ns += ns_h;
    if (!ok_l) {
        t->lifted_failed++;
        differ(path, way, "lifted returned (sum) / rawLen", ret_l, in->raw_len);
    }
    if (ok_l != ok_h || ret_l != ret_h) {
        t->differ++;
        differ(path, way, "returns lifted / hooked", ret_l, ret_h);
    } else if (memcmp(ref, raw, in->raw_len)) {
        uint64_t at = 0;
        while (ref[at] == raw[at]) at++;
        t->differ++;
        differ(path, way, "first different byte at / of", at, in->raw_len);
    } else if (ok_l) {
        t->same++, t->bytes += in->raw_len;
    }
    if (in->have_want && !step) {
        const int good = ret_l == in->want_ret && (ret_l != in->raw_len || fnv(ref, in->raw_len) == in->want_hash);
        if (good) t->hash_ok++;
        else t->hash_bad++, differ(path, way, "captured result / hash does not match the lifted run", ret_l, in->want_ret);
    }
}

static void report(const char *way, const Tally *t) {
    const double mb = t->bytes / 1048576.0;
    printf("%s: %llu inputs, %llu calls, %.1f MB out; identical %llu, different %llu, lifted failed %llu, skipped %llu; "
           "lifted %.0f ms (%.0f MB/s), hooked %.0f ms (%.0f MB/s)",
           way, (unsigned long long)t->inputs, (unsigned long long)t->calls, mb, (unsigned long long)t->same,
           (unsigned long long)t->differ, (unsigned long long)t->lifted_failed, (unsigned long long)t->skipped,
           t->lifted_ns / 1e6, t->lifted_ns ? mb / (t->lifted_ns / 1e9) : 0.0, t->hooked_ns / 1e6,
           t->hooked_ns ? mb / (t->hooked_ns / 1e9) : 0.0);
    if (t->hash_ok || t->hash_bad)
        printf("; captured hashes matched %llu, not %llu", (unsigned long long)t->hash_ok,
               (unsigned long long)t->hash_bad);
    printf("\n");
}

int main(int argc, char **argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: native_decomp_test <image.bin> <image base> <list> [whole|step|both]\n");
        return 2;
    }
    LARGE_INTEGER fq;
    QueryPerformanceFrequency(&fq);
    qpf_ = 1e9 / (double)fq.QuadPart;
    const char *ways = argc > 4 ? argv[4] : "both";
    const int do_whole = strcmp(ways, "step") != 0, do_step = strcmp(ways, "whole") != 0;
    if (!map_image(argv[1], strtoull(argv[2], NULL, 0))) {
        fprintf(stderr, "cannot map %s\n", argv[1]);
        return 2;
    }
    if (!commit(STACK, 1u << 20) || !commit(TLS, 64u << 10) || !commit(DECMEM, DECMEM_SIZE) || !commit(HEAP, HEAP_SIZE)) {
        fprintf(stderr, "cannot map the stack / TLS / decoder memory / heap\n");
        return 2;
    }
    FILE *list = fopen(argv[3], "r");
    if (!list) {
        fprintf(stderr, "cannot read %s\n", argv[3]);
        return 2;
    }
    char line[2048];
    int bad_inputs = 0;
    while (fgets(line, sizeof line, list)) {
        line[strcspn(line, "\r\n")] = 0;
        if (strlen(line) < 5) continue;
        line[3] = 0;
        const char *kind = line, *path = line + 4;
        Input in;
        if (!load(kind, path, &in)) {
            printf("BAD INPUT %s\n", path);
            bad_inputs++;
            free(in.file);
            continue;
        }
        uint8_t *ref = (uint8_t *)malloc(in.raw_len ? in.raw_len : 1);
        if (!ref || !commit(COMP, in.comp_len + GUARD) || !commit(RAW, in.raw_len + GUARD)) {
            fprintf(stderr, "out of memory for %s\n", path);
            return 2;
        }
        memcpy(A64_PTR(COMP), in.comp, in.comp_len);
        memset((uint8_t *)A64_PTR(COMP) + in.comp_len, 0, GUARD);
        if (do_whole) compare(path, &in, 0, ref, &whole_);
        if (do_step) compare(path, &in, 1, ref, &step_);
        release(COMP);
        release(RAW);
        free(ref);
        free(in.file);
    }
    fclose(list);
    if (do_whole) report("whole", &whole_);
    if (do_step) report("step", &step_);
    printf("decoder memory taken from Oodle's allocator: %llu times\n", (unsigned long long)heap_allocs_);
    hos_decomp_log_now();
    const int differ_n = (int)(whole_.differ + step_.differ + whole_.lifted_failed + step_.lifted_failed +
                               whole_.hash_bad + bad_inputs);
    printf("result: %s\n", differ_n ? "DIFFERENCES" : "all identical");
    return differ_n ? 1 : 0;
}
