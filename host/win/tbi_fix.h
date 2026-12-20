/* A64_NO_TBI build: what the console's top-byte-ignore does, at fault time instead of in every access. A guest address
   with a top byte makes a non-canonical host address; Windows reports it as an access violation at address -1. The x86
   instruction's base and index registers are decoded, a register whose value without its top byte lies in the guest
   window (as a guest address, or already added to A64_HOST_BASE) loses the top byte, and the instruction runs again.
   Returns 1 when a register changed. Not covered: accesses with no register operand, and a tag that a later
   instruction would have read from that register (the register loses it). */
#ifndef AFTERGLOW_GAME_LIB
extern const uint32_t a64_fn_count;
extern const A64Fn a64_fn_ptr[];
#endif

static int tbi_in_lifted_text(uint64_t rip) {
    static volatile LONG ready;
    static uint64_t lo, hi;
    static HMODULE exe_mod;
    if (__builtin_expect(!__atomic_load_n(&ready, __ATOMIC_ACQUIRE), 0)) {
        uint64_t a = ~0ULL, b = 0;
        for (uint32_t i = 0; i < a64_fn_count; i++) {
            const uint64_t p = (uint64_t)(uintptr_t)a64_fn_ptr[i];
            if (p && p < a) a = p;
            if (p > b) b = p;
        }
        lo = a;
        hi = b ? b + (4ULL << 20) : 0;   /* (last lifted function's body) */
        exe_mod = GetModuleHandleA(NULL);
        __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    }
    if (rip < lo || rip >= hi) return 0;
    HMODULE mod = NULL;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              (LPCSTR)(uintptr_t)rip, &mod) && mod == exe_mod;
}

static int tbi_fix_reg(uint64_t *r) {
    const uint64_t v = *r, low = v & 0x00FFFFFFFFFFFFFFull, win = 1ull << 39;
    if (!(v >> 56) || !(low < win || low - (uint64_t)(uintptr_t)A64_MEM < win)) return 0;
    *r = low;
    return 1;
}
static int tbi_fix(const EXCEPTION_RECORD *er, CONTEXT *k) {
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2 ||
        er->ExceptionInformation[1] != ~(ULONG_PTR)0 || er->ExceptionInformation[0] == 8) return 0;
    if (!tbi_in_lifted_text(k->Rip)) return 0;
    const uint8_t *p = (const uint8_t *)k->Rip;
    uint64_t *const reg[16] = {(uint64_t *)&k->Rax, (uint64_t *)&k->Rcx, (uint64_t *)&k->Rdx, (uint64_t *)&k->Rbx,
                               (uint64_t *)&k->Rsp, (uint64_t *)&k->Rbp, (uint64_t *)&k->Rsi, (uint64_t *)&k->Rdi,
                               (uint64_t *)&k->R8,  (uint64_t *)&k->R9,  (uint64_t *)&k->R10, (uint64_t *)&k->R11,
                               (uint64_t *)&k->R12, (uint64_t *)&k->R13, (uint64_t *)&k->R14, (uint64_t *)&k->R15};
    int b = 0, x = 0;
    while (*p == 0x26 || *p == 0x2E || *p == 0x36 || *p == 0x3E || *p == 0x64 || *p == 0x65 ||
           *p == 0x66 || *p == 0x67 || *p == 0xF0 || *p == 0xF2 || *p == 0xF3) p++;
    if (*p == 0x62) return 0;                                    /* EVEX: not decoded here */
    if (*p == 0xC5) p += 2;                                      /* VEX, two bytes: map 0F, no X or B */
    else if (*p == 0xC4) { x = !(p[1] & 0x40); b = !(p[1] & 0x20); p += 3; }
    else {
        if ((*p & 0xF0) == 0x40) { x = *p >> 1 & 1; b = *p & 1; p++; }
        if (*p == 0x0F) { p++; if (*p == 0x38 || *p == 0x3A) p++; }
        else if ((*p >= 0xA0 && *p <= 0xA3) || *p == 0xD7) return 0;         /* moffs / xlat: no ModRM byte */
        else if ((*p >= 0xA4 && *p <= 0xA7) || (*p >= 0xAA && *p <= 0xAF))   /* string instructions: rsi and rdi */
            return tbi_fix_reg(reg[6]) | tbi_fix_reg(reg[7]);
    }
    const uint8_t m = p[1];                                      /* (p: the opcode byte) */
    if (m >> 6 == 3) return 0;
    if ((m & 7) != 4) return (m >> 6 == 0 && (m & 7) == 5) ? 0 : tbi_fix_reg(reg[(m & 7) | b << 3]);
    const int sb = (p[2] & 7) | b << 3, si = (p[2] >> 3 & 7) | x << 3;
    int done = 0;
    if (!(m >> 6 == 0 && (p[2] & 7) == 5)) done |= tbi_fix_reg(reg[sb]);
    if (si != 4 && p[2] >> 6 == 0) done |= tbi_fix_reg(reg[si]);
    return done;
}
