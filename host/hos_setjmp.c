/* (afterglow) setjmp / longjmp in lifted code.

   The guest's __setjmp and longjmp (sdk+0xaec40 / +0xaed50, musl's with pointer-auth hashes) run as lifted code and
   save and restore the guest registers themselves. What lifting breaks is longjmp's last instruction, BR x30 to the
   setjmp call's return address: in lifted code that address is the middle of a C function, not an entry, so the
   indirect jump trapped (OoT's UpdateTextBoxTextureThread, at 0x81681690). And the function that called setjmp may
   have returned by then: 0x81681670 is a wrapper that returns setjmp's result, which works on the console because
   its stack frame is still intact when longjmp comes back to it.

   So the lifter (a64_lift.py find_setjmp_owners) makes each setjmp return address an entry, and the C function of a
   function that calls setjmp (its "owner") is a wrapper around its lifted body (a64_lift.py setjmp_wrapper):

       f_owner: { void **sj = recomp_sj_push(c, r0..r3); if (recomp_sj_setjmp(sj) == 0) f_owner_sj(c);
                  else a64_icall(c, recomp_sj_target(sj)); recomp_sj_pop(sj); }

   a frame alive while the owner runs, whichever way it was entered (the wrap used to sit at the direct calls
   only, so a tail call or a pointer call into an owner had none). A jump that misses
   (a64_call_miss) to one of a pushed slot's return addresses is a longjmp: the guest registers are restored already
   (x0 the value, SP and x30 as setjmp saw them), so the newest such slot is taken (slots above it dropped), and
   recomp_sj_longjmp brings the host back to that wrapper, which runs the owner's code from the return address: what
   the owner would have done, ending in its own return to the caller.

   (recomp_sj_setjmp / recomp_sj_longjmp are this file's own, in assembly: every Win64 callee-saved register, xmm6-15
   with them, and the stack pointer and return address. clang's __builtin_setjmp, which this used first, saves the
   frame address, which on Win64 sits 128 bytes below the frame pointer clang addresses the frame's spill slots with,
   and its longjmp set rbp to it: the caller's reloads of c and the slot read garbage, and the text box thread
   called a stack address after its first longjmp.) */
#include "hos.h"
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <string.h>

#define DEPTH 256
/* (buf: recomp_sj_setjmp's 248 bytes; v8_depth: the thread's v8 slots when pushed, a longjmp here drops newer ones) */
typedef struct { uint64_t rets[4], target; int v8_depth; void *buf[32]; } SjSlot;
typedef struct { SjSlot slot[DEPTH]; int depth, overflow; } SjStack;
static _Thread_local SjStack *stack;

/* HOS_SETJMP_STATS=1 (diagnostic, printed with HOS_PROFILE): setjmp owner calls (a host setjmp each) and longjmps to
   them, by owner (its first setjmp return address); v8 slot pushes (a host setjmp each) and unwinds */
#define SJS_OWNERS 64
typedef struct { uint64_t key; int64_t calls, jumps, value, was_calls, was_jumps; char thread[16]; } SjsOwner;
static SjsOwner sjs[SJS_OWNERS];
static int64_t sjs_more_calls, sjs_more_jumps, sjs_v8_push, sjs_v8_unwind;   /* (more: owners past the table) */
static int sjs_on = -1;

static int sjs_init(void) {
    const char *e = getenv("HOS_SETJMP_STATS"), *p = getenv("HOS_PROFILE");
    const int v = e && atoi(e) != 0;
    if (v && !(p && atoi(p) > 0)) hos_log("HOS_SETJMP_STATS: printed every HOS_PROFILE=<seconds>, which is not set");
    __atomic_store_n(&sjs_on, v, __ATOMIC_RELAXED);
    return v;
}
#define SJS_ON() __builtin_expect(sjs_on < 0 ? sjs_init() : sjs_on, 0)
#define SJS_ADD(x) __atomic_fetch_add(&(x), 1, __ATOMIC_RELAXED)

static void sjs_count(uint64_t key, int jump, uint64_t value) {   /* (open addressing, insert only) */
    unsigned i = (unsigned)(((key >> 2) * 0x9E3779B97F4A7C15ULL) >> 58);
    for (int n = 0; key && n < SJS_OWNERS; n++, i = (i + 1) & (SJS_OWNERS - 1)) {
        SjsOwner *o = &sjs[i];
        uint64_t v = __atomic_load_n(&o->key, __ATOMIC_ACQUIRE);
        if (!v && __atomic_compare_exchange_n(&o->key, &v, key, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            HosThread *t = hos_self();
            if (t && hos_thread_name(t)) strncpy(o->thread, hos_thread_name(t), sizeof o->thread - 1);
            v = key;
        }
        if (v != key) continue;
        if (jump) SJS_ADD(o->jumps), __atomic_store_n(&o->value, (int64_t)value, __ATOMIC_RELAXED);
        else SJS_ADD(o->calls);
        return;
    }
    if (jump) SJS_ADD(sjs_more_jumps);
    else SJS_ADD(sjs_more_calls);
}

void hos_setjmp_report(double wall_ns) {
    if (!SJS_ON() || wall_ns <= 0) return;
    static int64_t was_more_calls, was_more_jumps, was_v8_push, was_v8_unwind;
    const double s = wall_ns / 1e9;
    int64_t dc[SJS_OWNERS], dj[SJS_OWNERS], calls = 0, jumps = 0;
    int idx[SJS_OWNERS], n = 0;
    for (int i = 0; i < SJS_OWNERS; i++) {
        SjsOwner *o = &sjs[i];
        if (!__atomic_load_n(&o->key, __ATOMIC_ACQUIRE)) continue;
        const int64_t c = __atomic_load_n(&o->calls, __ATOMIC_RELAXED);
        const int64_t j = __atomic_load_n(&o->jumps, __ATOMIC_RELAXED);
        dc[i] = c - o->was_calls, dj[i] = j - o->was_jumps;
        o->was_calls = c, o->was_jumps = j;
        calls += dc[i], jumps += dj[i];
        if (dc[i] || dj[i]) idx[n++] = i;
    }
    const int64_t mc = __atomic_load_n(&sjs_more_calls, __ATOMIC_RELAXED) - was_more_calls,
                  mj = __atomic_load_n(&sjs_more_jumps, __ATOMIC_RELAXED) - was_more_jumps,
                  vp = __atomic_load_n(&sjs_v8_push, __ATOMIC_RELAXED) - was_v8_push,
                  vu = __atomic_load_n(&sjs_v8_unwind, __ATOMIC_RELAXED) - was_v8_unwind;
    was_more_calls += mc, was_more_jumps += mj, was_v8_push += vp, was_v8_unwind += vu;
    calls += mc, jumps += mj;
    char line[1000];
    int len = snprintf(line, sizeof line, "prof: setjmp over %.2f s: owners called %lld (%.0f/s), longjmps %lld "
                       "(%.0f/s); v8 slots pushed %lld (%.0f/s), unwound %lld (%.0f/s)", s, (long long)calls, calls / s,
                       (long long)jumps, jumps / s, (long long)vp, vp / s, (long long)vu, vu / s);
    if (mc || mj)
        snprintf(line + len, sizeof line - len, "; past the %d-owner table: called %lld, longjmps %lld", SJS_OWNERS,
                 (long long)mc, (long long)mj);
    hos_log("%s", line);
    if (!n) return;
    for (int a = 0; a < n; a++)   /* (busiest first) */
        for (int b = a + 1; b < n; b++)
            if (dc[idx[b]] + dj[idx[b]] > dc[idx[a]] + dj[idx[a]]) {
                const int t = idx[a];
                idx[a] = idx[b], idx[b] = t;
            }
    len = snprintf(line, sizeof line, "prof: setjmp owners (return address, thread: called/s, longjmps/s, "
                   "last value):");
    for (int a = 0; a < n && a < 8 && len < (int)sizeof line - 100; a++) {
        const SjsOwner *o = &sjs[idx[a]];
        len += snprintf(line + len, sizeof line - len, " %#llx %s: %.0f, %.0f", (unsigned long long)o->key,
                        o->thread[0] ? o->thread : "?", dc[idx[a]] / s, dj[idx[a]] / s);
        if (dj[idx[a]]) len += snprintf(line + len, sizeof line - len, ", %lld",
                                        (long long)__atomic_load_n(&o->value, __ATOMIC_RELAXED));
        len += snprintf(line + len, sizeof line - len, ";");
    }
    hos_log("%s", line);
}

#ifdef _WIN32
/* buf: rbx rbp rdi rsi r12 r13 r14 r15 at 0-56, rsp (after the return) at 64, the return address at 72, xmm6-15 at
   80-224, mxcsr at 240 and the x87 control word at 244 */
__attribute__((naked, returns_twice)) int recomp_sj_setjmp(void **buf) {
    __asm__ volatile(
        "movq %rbx, 0(%rcx)\n\t"
        "movq %rbp, 8(%rcx)\n\t"
        "movq %rdi, 16(%rcx)\n\t"
        "movq %rsi, 24(%rcx)\n\t"
        "movq %r12, 32(%rcx)\n\t"
        "movq %r13, 40(%rcx)\n\t"
        "movq %r14, 48(%rcx)\n\t"
        "movq %r15, 56(%rcx)\n\t"
        "leaq 8(%rsp), %rdx\n\t"
        "movq %rdx, 64(%rcx)\n\t"
        "movq (%rsp), %rdx\n\t"
        "movq %rdx, 72(%rcx)\n\t"
        "movdqu %xmm6, 80(%rcx)\n\t"
        "movdqu %xmm7, 96(%rcx)\n\t"
        "movdqu %xmm8, 112(%rcx)\n\t"
        "movdqu %xmm9, 128(%rcx)\n\t"
        "movdqu %xmm10, 144(%rcx)\n\t"
        "movdqu %xmm11, 160(%rcx)\n\t"
        "movdqu %xmm12, 176(%rcx)\n\t"
        "movdqu %xmm13, 192(%rcx)\n\t"
        "movdqu %xmm14, 208(%rcx)\n\t"
        "movdqu %xmm15, 224(%rcx)\n\t"
        "stmxcsr 240(%rcx)\n\t"
        "fnstcw 244(%rcx)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t");
}

__attribute__((naked, noreturn)) static void recomp_sj_longjmp(void **buf, int value) {
    __asm__ volatile(
        "movq 0(%rcx), %rbx\n\t"
        "movq 8(%rcx), %rbp\n\t"
        "movq 16(%rcx), %rdi\n\t"
        "movq 24(%rcx), %rsi\n\t"
        "movq 32(%rcx), %r12\n\t"
        "movq 40(%rcx), %r13\n\t"
        "movq 48(%rcx), %r14\n\t"
        "movq 56(%rcx), %r15\n\t"
        "movdqu 80(%rcx), %xmm6\n\t"
        "movdqu 96(%rcx), %xmm7\n\t"
        "movdqu 112(%rcx), %xmm8\n\t"
        "movdqu 128(%rcx), %xmm9\n\t"
        "movdqu 144(%rcx), %xmm10\n\t"
        "movdqu 160(%rcx), %xmm11\n\t"
        "movdqu 176(%rcx), %xmm12\n\t"
        "movdqu 192(%rcx), %xmm13\n\t"
        "movdqu 208(%rcx), %xmm14\n\t"
        "movdqu 224(%rcx), %xmm15\n\t"
        "ldmxcsr 240(%rcx)\n\t"
        "fldcw 244(%rcx)\n\t"
        "movl %edx, %eax\n\t"
        "testl %eax, %eax\n\t"
        "jnz 1f\n\t"
        "incl %eax\n\t"
        "1:\n\t"
        "movq 64(%rcx), %rsp\n\t"
        "jmpq *72(%rcx)\n\t");
}

#elif defined(__aarch64__)
/* (arm64) AAPCS64 callee-saved state: x19-x30 at 0-88, sp at 96, d8-d15 at 104-160, FPCR at 168. x18 is the
   platform's and is left alone. */
__attribute__((naked, returns_twice)) int recomp_sj_setjmp(void **buf) {
    __asm__ volatile(
        "stp x19, x20, [x0, #0]\n\t"
        "stp x21, x22, [x0, #16]\n\t"
        "stp x23, x24, [x0, #32]\n\t"
        "stp x25, x26, [x0, #48]\n\t"
        "stp x27, x28, [x0, #64]\n\t"
        "stp x29, x30, [x0, #80]\n\t"
        "mov x1, sp\n\t"
        "str x1, [x0, #96]\n\t"
        "stp d8, d9, [x0, #104]\n\t"
        "stp d10, d11, [x0, #120]\n\t"
        "stp d12, d13, [x0, #136]\n\t"
        "stp d14, d15, [x0, #152]\n\t"
        "mrs x1, fpcr\n\t"
        "str x1, [x0, #168]\n\t"
        "mov w0, #0\n\t"
        "ret\n\t");
}

__attribute__((naked, noreturn)) static void recomp_sj_longjmp(void **buf, int value) {
    __asm__ volatile(
        "ldp x19, x20, [x0, #0]\n\t"
        "ldp x21, x22, [x0, #16]\n\t"
        "ldp x23, x24, [x0, #32]\n\t"
        "ldp x25, x26, [x0, #48]\n\t"
        "ldp x27, x28, [x0, #64]\n\t"
        "ldp x29, x30, [x0, #80]\n\t"
        "ldr x2, [x0, #96]\n\t"
        "mov sp, x2\n\t"
        "ldp d8, d9, [x0, #104]\n\t"
        "ldp d10, d11, [x0, #120]\n\t"
        "ldp d12, d13, [x0, #136]\n\t"
        "ldp d14, d15, [x0, #152]\n\t"
        "ldr x2, [x0, #168]\n\t"
        "msr fpcr, x2\n\t"
        "cmp w1, #0\n\t"
        "csinc w0, w1, wzr, ne\n\t"
        "ret\n\t");
}

#else
/* (linux) the System V ABI's: the buffer as above, its callee-saved registers only (rbx rbp r12-r15: rdi, rsi and the
   xmm registers are the caller's to keep there), buf in rdi and the value in esi */
__attribute__((naked, returns_twice)) int recomp_sj_setjmp(void **buf) {
    __asm__ volatile(
        "movq %rbx, 0(%rdi)\n\t"
        "movq %rbp, 8(%rdi)\n\t"
        "movq %r12, 32(%rdi)\n\t"
        "movq %r13, 40(%rdi)\n\t"
        "movq %r14, 48(%rdi)\n\t"
        "movq %r15, 56(%rdi)\n\t"
        "leaq 8(%rsp), %rdx\n\t"
        "movq %rdx, 64(%rdi)\n\t"
        "movq (%rsp), %rdx\n\t"
        "movq %rdx, 72(%rdi)\n\t"
        "stmxcsr 240(%rdi)\n\t"
        "fnstcw 244(%rdi)\n\t"
        "xorl %eax, %eax\n\t"
        "ret\n\t");
}

__attribute__((naked, noreturn)) static void recomp_sj_longjmp(void **buf, int value) {
    __asm__ volatile(
        "movq 0(%rdi), %rbx\n\t"
        "movq 8(%rdi), %rbp\n\t"
        "movq 32(%rdi), %r12\n\t"
        "movq 40(%rdi), %r13\n\t"
        "movq 48(%rdi), %r14\n\t"
        "movq 56(%rdi), %r15\n\t"
        "ldmxcsr 240(%rdi)\n\t"
        "fldcw 244(%rdi)\n\t"
        "movl %esi, %eax\n\t"
        "testl %eax, %eax\n\t"
        "jnz 1f\n\t"
        "incl %eax\n\t"
        "1:\n\t"
        "movq 64(%rdi), %rsp\n\t"
        "jmpq *72(%rdi)\n\t");
}

#endif

/* (afterglow) V8 frames that catch exceptions. The lifter (lifter/v8entry.py) wraps JSEntry's trampoline call and
   InterpreterEntryTrampoline's bytecode dispatch in a slot (a host setjmp). CEntry's BR to a handler (JSEntry's, fp 0;
   InterpreterEnterAtBytecode, the catching frame's fp) longjmps back to that call, which runs the handler there.
   lifter/v8catch.py adds the calls inside the embedded builtins that their handler tables name (a try / catch in
   Torque / CSA code): resume = the handler label in the builtin, matched by the builtin frame's fp. */
#define V8_CHUNK 256
#define V8_CHUNKS 256   /* (65536 nested slots on a thread; frames past them run without one) */
typedef struct {
    uint64_t resume_addr;
    uint64_t guest_sp;
    uint64_t guest_fp;
    uint64_t handler_sp;
    int index;      /* (its depth: chunks never move, so the buf pointer a frame holds stays its slot) */
    int sj_depth;   /* (the setjmp slots below it: an unwind drops the ones of the frames it skips) */
    void *buf[32];
} V8EntrySlot;
typedef struct { V8EntrySlot *chunk[V8_CHUNKS]; int depth; } V8EntryStack;
static _Thread_local V8EntryStack *v8_stack;
/* The resume addresses pushed so far, any thread: hos_v8_unwind's targets. A set (open addressing, insert only), as
   every BR that misses its site cache asks it: about 100 addresses with the builtin catches, one probe or a few. */
#define V8_RESUMES 4096
static uint64_t v8_resumes[V8_RESUMES];

static V8EntrySlot *v8_slot(int i) { return &v8_stack->chunk[i / V8_CHUNK][i % V8_CHUNK]; }

static unsigned v8_hash(uint64_t a) { return (unsigned)(((a >> 2) * 0x9E3779B97F4A7C15ULL) >> 52); }   /* (12 bits) */

static void v8_resume_seen(uint64_t r) {
    unsigned i = v8_hash(r);
    for (int n = 0; n < V8_RESUMES; n++, i = (i + 1) & (V8_RESUMES - 1)) {
        uint64_t v = __atomic_load_n(&v8_resumes[i], __ATOMIC_ACQUIRE);
        if (v == r) return;
        if (!v && (__atomic_compare_exchange_n(&v8_resumes[i], &v, r, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) || v == r))
            return;
    }
    static int logged;
    if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
        hos_log("v8_unwind: more than %d resume addresses: %#llx and later ones are not unwind targets", V8_RESUMES,
                (unsigned long long)r);
}

void **recomp_v8_push(Ctx *c, uint64_t resume_addr, uint64_t guest_sp, uint64_t guest_fp) {
    (void)c;
    if (!v8_stack) v8_stack = (V8EntryStack *)calloc(1, sizeof *v8_stack);
    V8EntryStack *v = v8_stack;
    const int d = v ? v->depth : 0;
    if (!v || d >= V8_CHUNK * V8_CHUNKS || (!v->chunk[d / V8_CHUNK] &&
        !(v->chunk[d / V8_CHUNK] = (V8EntrySlot *)calloc(V8_CHUNK, sizeof(V8EntrySlot))))) {
        static int logged;
        if (!__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED))
            hos_log("v8_unwind: no slot for a v8 frame on thread %s (%d nested): it runs without one",
                    hos_thread_name(hos_self()), d);
        static _Thread_local V8EntrySlot spare;
        spare.index = -1;
        return spare.buf;
    }
    V8EntrySlot *s = v8_slot(d);
    s->index = v->depth++;
    s->resume_addr = resume_addr;
    s->guest_sp = guest_sp;
    s->guest_fp = guest_fp;
    s->handler_sp = guest_fp - 32;
    s->sj_depth = stack ? stack->depth : 0;
    v8_resume_seen(resume_addr);
    if (SJS_ON()) SJS_ADD(sjs_v8_push);
    return s->buf;
}

/* HOS_V8_TRACE=1: each unwind logs the exception (x0 at CEntry's jump) and its strings (V8 9.4, compressed pointers) */
static int v8_peek(uint64_t a, void *out, size_t n) {
    MEMORY_BASIC_INFORMATION mbi;
    if (a >= HOS_GUEST_SPACE - n || !VirtualQuery(GP(a), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT ||
        (uint64_t)((char *)mbi.BaseAddress + mbi.RegionSize - (char *)GP(a)) < n) return 0;
    memcpy(out, GP(a), n);
    return 1;
}

static unsigned v8_type(uint64_t cage, uint64_t v) {   /* a tagged object's instance type (0x10000: not one) */
    uint32_t map;
    uint16_t t;
    if (!(v & 1) || !v8_peek(v - 1, &map, 4) || !v8_peek(cage + map - 1 + 8, &t, 2)) return 0x10000;
    return t;
}

static int v8_string(uint64_t cage, uint64_t v, char *buf, int cap) {
    for (int hop = 0; hop < 4; hop++) {
        const unsigned t = v8_type(cage, v);
        uint32_t len, next;
        if (t >= 0x80) return 0;
        if ((t & 7) == 1 || (t & 7) == 5) {   /* (cons: its first part; thin: the string it stands for) */
            if (!v8_peek(v - 1 + 12, &next, 4)) return 0;
            v = cage + next;
            continue;
        }
        if ((t & 7) || !v8_peek(v - 1 + 8, &len, 4)) return 0;
        int n = 0;
        for (uint32_t i = 0; i < len && n < cap - 1; i++) {
            uint16_t ch = 0;
            if (!v8_peek(v - 1 + 12 + ((t & 8) ? i : 2 * i), &ch, (t & 8) ? 1 : 2)) break;
            buf[n++] = ch >= 0x20 && ch < 0x7f ? (char)ch : '?';
        }
        buf[n] = 0;
        return 1;
    }
    return 0;
}

static void v8_trace_exception(Ctx *c) {
    const uint64_t v = c->x[0], cage = (c->x[28] ? c->x[28] : v) & ~0xffffffffULL;
    char s[200];
    if (v8_string(cage, v, s, sizeof s)) {
        hos_log("v8 exception: string \"%s\"", s);
        return;
    }
    hos_log("v8 exception: %#llx, type %#x", (unsigned long long)v, v8_type(cage, v));
    uint32_t f, p;
    for (int off = 4; off < 4 + 4 * 16; off += 4)   /* (properties, elements, then the in-object fields) */
        if (v8_peek(v - 1 + off, &f, 4) && v8_string(cage, cage + f, s, sizeof s))
            hos_log("  field +%#x: \"%s\"", off, s);
    if (v8_peek(v - 1 + 4, &p, 4))
        for (int off = 8; off < 8 + 4 * 16; off += 4)   /* (a property array's slots) */
            if (v8_peek(cage + p - 1 + off, &f, 4) && v8_string(cage, cage + f, s, sizeof s))
                hos_log("  property slot +%#x: \"%s\"", off, s);
}

void recomp_v8_pop(void **buf) {
    const V8EntrySlot *s = (const V8EntrySlot *)((char *)buf - offsetof(V8EntrySlot, buf));
    if (v8_stack && s->index >= 0 && s->index < v8_stack->depth) v8_stack->depth = s->index;
}

static int v8_is_resume(uint64_t t) {
    if (t == 0x80025dd8ULL || t == 0x80025ef8ULL || t == 0x80026018ULL) return 1;   /* (JSEntry's: fatal with no slot) */
    unsigned i = v8_hash(t);
    for (int n = 0; n < V8_RESUMES; n++, i = (i + 1) & (V8_RESUMES - 1)) {
        const uint64_t v = __atomic_load_n(&v8_resumes[i], __ATOMIC_ACQUIRE);
        if (v == t) return 1;
        if (!v) return 0;
    }
    return 0;
}

static void hos_v8_unwind(Ctx *c, uint64_t target) {
    if (!v8_is_resume(target)) return;
    /* (a JSEntry handler comes with fp 0 and the handler's sp; InterpreterEnterAtBytecode with the catching frame's fp) */
    const uint64_t sp = c->x[31], fp = c->x[29];
    const int depth = v8_stack ? v8_stack->depth : 0;
    int match = -1;
    for (int i = depth - 1; i >= 0 && match < 0; i--) {
        const V8EntrySlot *s = v8_slot(i);
        if (s->resume_addr == target && (fp ? s->guest_fp == fp : s->handler_sp == sp)) match = i;
    }
    for (int i = depth - 1; i >= 0 && match < 0 && !fp; i--) {
        const V8EntrySlot *s = v8_slot(i);
        if (s->resume_addr == target && (s->guest_sp == sp || sp <= s->guest_fp)) match = i;
    }
    if (match < 0) {
        if (!depth)
            hos_log("FATAL: v8 resume to %#llx on thread %s (sp %#llx, fp %#llx) but no live v8 slots on thread",
                    (unsigned long long)target, hos_thread_name(hos_self()), (unsigned long long)sp,
                    (unsigned long long)fp);
        else
            hos_log("FATAL: v8 resume to %#llx on thread %s (guest sp %#llx, fp %#llx) matched none of %d live slots "
                    "(the newest 16):", (unsigned long long)target, hos_thread_name(hos_self()),
                    (unsigned long long)sp, (unsigned long long)fp, depth);
        for (int i = depth - 1; i >= 0 && i >= depth - 16; i--) {
            const V8EntrySlot *s = v8_slot(i);
            hos_log("  slot[%d]: resume=%#llx fp=%#llx handler_sp=%#llx call_sp=%#llx",
                    i, (unsigned long long)s->resume_addr, (unsigned long long)s->guest_fp,
                    (unsigned long long)s->handler_sp, (unsigned long long)s->guest_sp);
        }
        abort();
    }
    static int sync_trace = -1, v8_trace = -1;
    if (sync_trace < 0) sync_trace = getenv("HOS_SYNC_TRACE") != NULL;
    if (v8_trace < 0) v8_trace = getenv("HOS_V8_TRACE") != NULL;
    if (sync_trace || v8_trace) {
        static volatile LONG step72_count;
        LONG cnt = InterlockedIncrement(&step72_count);
        hos_log("v8 resume unwind to %#llx on thread %s (guest sp %#llx, fp %#llx, slot %d of %d, fire #%ld)",
                (unsigned long long)target, hos_thread_name(hos_self()), (unsigned long long)sp,
                (unsigned long long)fp, match, depth, cnt);
    }
    if (v8_trace) v8_trace_exception(c);
    if (SJS_ON()) SJS_ADD(sjs_v8_unwind);
    V8EntrySlot *s = v8_slot(match);
    v8_stack->depth = match + 1;
    if (stack && stack->depth > s->sj_depth) stack->depth = s->sj_depth;
    recomp_sj_longjmp(s->buf, 1);
}

void **recomp_sj_push(Ctx *c, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3) {
    (void)c;
    if (!stack) stack = (SjStack *)calloc(1, sizeof *stack);
    if (stack->depth >= DEPTH) {   /* (too deep: the outermost slots go, as they are the least likely targets) */
        memmove(&stack->slot[0], &stack->slot[1], sizeof stack->slot[0] * (DEPTH - 1));
        stack->depth = DEPTH - 1;
        if (!stack->overflow++) hos_log("setjmp: more than %d nested setjmp owners on this thread", DEPTH);
    }
    SjSlot *s = &stack->slot[stack->depth++];
    s->rets[0] = r0, s->rets[1] = r1, s->rets[2] = r2, s->rets[3] = r3, s->target = 0;
    s->v8_depth = v8_stack ? v8_stack->depth : 0;
    if (SJS_ON()) sjs_count(r0, 0, 0);
    return s->buf;
}

uint64_t recomp_sj_target(void **buf) { return ((SjSlot *)((char *)buf - offsetof(SjSlot, buf)))->target; }

void recomp_sj_pop(void **buf) {
    if (!stack) return;
    const int i = (int)(((SjSlot *)((char *)buf - offsetof(SjSlot, buf))) - stack->slot);
    if (i >= 0 && i < DEPTH && i < stack->depth) stack->depth = i;
}

/* a64_call_miss's first question: a longjmp to a pushed setjmp owner? (does not return when it is) */
void hos_setjmp_return(Ctx *c, uint64_t target) {
    if (!target) return;
    hos_v8_unwind(c, target);
    if (!stack || !stack->depth) return;
    for (int i = stack->depth - 1; i >= 0; i--) {
        SjSlot *s = &stack->slot[i];
        if (s->rets[0] != target && s->rets[1] != target && s->rets[2] != target && s->rets[3] != target) continue;
        static volatile LONG logged;
        if (InterlockedIncrement(&logged) <= 4)
            hos_log("longjmp to %#llx (value %llu, %d slots above dropped)", (unsigned long long)target,
                    (unsigned long long)c->x[0], stack->depth - 1 - i);
        if (SJS_ON()) sjs_count(s->rets[0], 1, c->x[0]);
        s->target = target;
        stack->depth = i + 1;
        if (v8_stack && v8_stack->depth > s->v8_depth) v8_stack->depth = s->v8_depth;   /* (their frames are gone) */
        recomp_sj_longjmp(s->buf, 1);
    }
}

/* ...and every indirect jump's (third_party/a64-kit/rt a64_ijump_hook): the setjmp return addresses are entries too
   (the callers run them, recomp_sj_target), so the longjmp's BR finds a function there and never missed: it called
   the owner's code inside longjmp's own frame, which returned into longjmp's caller (0x8168215c, the UDF after OoT's
   BL longjmp: the text box thread's "branch to a non-function") */
void a64_ijump_hook(Ctx *c, uint64_t target) { hos_setjmp_return(c, target); }
