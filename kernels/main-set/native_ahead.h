/* HOS_READ_AHEAD=items,record (= all; off by default): the draw's two long loops fetch the data of their next items into the
   cache early. Nothing is computed ahead and nothing is written; the game's own code does all the work.
   items:  f_84507f60 takes four draw items at a time instead of one
   record: f_844fd4e0's list of recorded draws, looked at from the two functions that record one
   (MainThread's per-character jobs: HOS_READ_AHEAD_CHARS, host/hos_read_ahead.c) */
#pragma once
enum { RA_ITEMS = 1, RA_RECORD = 2, RA_TAKE = 4 };
#define RA_PART 0x857575e0ull   /* vtable of the part whose draw is f_81bb4280 (not in the enum: as an int it is negative) */
static int ra_mode = -1;
static __attribute__((noinline, cold)) int ra_parse(void) {
    const char *e = getenv("HOS_READ_AHEAD");
    char s[64] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int all = !!strstr(s, ",all,"), m = (all || strstr(s, ",items,") ? RA_ITEMS : 0) | (all || strstr(s, ",record,") ? RA_RECORD : 0);
    if (m) hos_log("read ahead:%s%s", m & RA_ITEMS ? " items" : "", m & RA_RECORD ? " record" : "");
    __atomic_store_n(&ra_mode, m, __ATOMIC_RELAXED);
    return m;
}
NK int ra_on(int bit) { const int m = __atomic_load_n(&ra_mode, __ATOMIC_RELAXED); return (UNLIKELY(m < 0) ? ra_parse() : m) & bit; }
/* a fetch never faults: the address may be anything */
NK void ahead(uint64_t a) { _mm_prefetch((const char *)P(a), _MM_HINT_T0); }
NK void ahead_run(uint64_t a, uint32_t n) { for (uint32_t i = 0; i < n; i += 64) ahead(a + i); }
NK int ra_ptr(uint64_t a) { return a >= 0x80000000ull && !(a >> 39) && !(a & 7); }     /* looks like a game object */

void imp__ZN2nn2os16GetCurrentThreadEv(Ctx *A64_NOESC c);   /* (host/hos_thread.c) */
/* f_84507f60(task, slice): [task+8] next item, [task+0x10] how many, [[task+0x38]+8] 16-byte items {object, two numbers},
   [task+0x40+8*slice] the slice's context. Runs the items, then the lifted body finds none left and ends the job. */
static void ra_run_items(Ctx *c) {
    const uint64_t task = c->x[0], slice = c->x[1], lr = c->x[30];
    const uint32_t n = R32(P(task + 0x10));
    const uint64_t v = R64(P(task + 0x38)), items = R64(P(v + 8)), end = R64(P(v + 16));
    if ((int32_t)n <= 0 || (end - items) >> 4 < n) return;
    const uint64_t ctx = R64(P(task + 0x40 + 8ull * R32(P(slice))));
    c->x[30] = 0x84507f8cull;
    imp__ZN2nn2os16GetCurrentThreadEv(c);
    put64(P(ctx + 0x730), c->x[0]);
    uint32_t *next = (uint32_t *)P(task + 8);
    while ((int32_t)__atomic_load_n(next, __ATOMIC_RELAXED) < (int32_t)n) {
        const int32_t i0 = (int32_t)__atomic_fetch_add(next, RA_TAKE, __ATOMIC_SEQ_CST);
        if (i0 >= (int32_t)n) break;
        const int k = (int32_t)n - i0 < RA_TAKE ? (int32_t)n - i0 : RA_TAKE;
        uint64_t o[RA_TAKE], sub[RA_TAKE];
        for (int j = 0; j < k; j++) {
            o[j] = R64(P(items + 16ull * (uint32_t)(i0 + j)));
            static const uint16_t at[] = {0, 0xa8, 0xc0, 0x108, 0x140, 0x18c, 0x1d0, 0x230, 0x350, 0x390, 0x3c0, 0x470};
            for (unsigned l = 0; l < sizeof at / sizeof *at; l++) ahead(o[j] + at[l]);
        }
        for (int j = 0; j < k; j++) {                       /* its first sub-mesh */
            sub[j] = R64(P(o[j])) == RA_PART && R64(P(o[j] + 0x108)) ? R64(P(o[j] + 0xc0)) : 0;
            if (sub[j]) ahead(sub[j]), ahead(sub[j] + 0xa8), ahead(sub[j] + 0x119), ahead(sub[j] + 0x148), ahead(sub[j] + 0x190), ahead(sub[j] + 0x1b8);
        }
        uint64_t mat[RA_TAKE];
        for (int j = 0; j < k; j++) {                       /* the matrix, the mesh */
            mat[j] = 0;
            if (!sub[j]) continue;
            const uint64_t m = R64(P(sub[j] + 0x148));
            if (ra_ptr(m)) ahead(m + 0x80), ahead(m + 0xc0);
            mat[j] = R64(P(sub[j] + 0xa8));
            if (ra_ptr(mat[j])) ahead(mat[j]), ahead(mat[j] + 0x100); else mat[j] = 0;
        }
        for (int j = 0; j < k; j++) {
            if (mat[j]) { const uint64_t b = R64(P(mat[j] + 0x10)); if (ra_ptr(b)) ahead(b + 0xa8), ahead(b + 0x374); }
            const uint64_t it = items + 16ull * (uint32_t)(i0 + j);
            put32(P(ctx + 0x6f0), R32(P(it + 8))), put32(P(ctx + 0x6f4), R32(P(it + 12)));
            c->x[0] = o[j], c->x[1] = ctx, c->x[30] = 0x84507ff4ull;
            A64_ICALL(c, R64(P(R64(P(o[j])) + 0x10)));
        }
    }
    c->x[0] = task, c->x[1] = slice, c->x[30] = lr;
}

/* f_844fd4e0(list, context, first, last): 48-byte entries at [list+8], how many at [list+0x10]; an entry's commands at [entry+0x10].
   A command that records a draw gets its data r: [r] geometry, [r+0x40] state, [r+0x140] material. */
static _Thread_local struct { uint64_t e; uint32_t at, end; } ra_l;
NK uint64_t ra_cmd(uint32_t i) { return R64(P(ra_l.e + 48ull * i + 0x10)); }
static void ra_list(const Ctx *c) {
    const uint32_t n = R32(P(c->x[0] + 0x10)), last = (uint32_t)c->x[3];
    ra_l.e = R64(P(c->x[0] + 8)), ra_l.at = (uint32_t)c->x[2], ra_l.end = last < n ? last : n;
    for (uint32_t i = ra_l.at; i < ra_l.end && i < ra_l.at + 4; i++) ahead(ra_l.e + 48ull * i), ahead_run(ra_cmd(i), 0x180);
}
static void ra_draw(uint64_t r) {
    uint32_t i = ra_l.at, stop = i + 16 < ra_l.end ? i + 16 : ra_l.end;
    while (i < stop && r - ra_cmd(i) > 64) i++;
    if (i >= stop) return;                                  /* not the first command of an entry */
    const uint64_t s = ra_cmd(i), off = r - s;              /* (the same command number: the same layout) */
    const uint16_t op = R16(P(s));
    ra_l.at = i + 1;
#define RA_NEXT(k) (i + (k) < ra_l.end && ra_cmd(i + (k)) && R16(P(ra_cmd(i + (k)))) == op ? ra_cmd(i + (k)) + off : 0)
    if (i + 5 < ra_l.end) ahead(ra_l.e + 48ull * (i + 5));
    if (i + 4 < ra_l.end) ahead_run(ra_cmd(i + 4), 0x180);
    uint64_t q = RA_NEXT(3);
    if (q) {
        const uint64_t g = R64(P(q)), x = R64(P(q + 0x40)), m = R64(P(q + 0x140));
        ahead(g), ahead(g + 0x40), ahead(m), ahead(m + 0x40), ahead_run(x, 0x140);
    }
    q = RA_NEXT(2);
    if (q) {
        const uint64_t g = R64(P(q)), m = R64(P(q + 0x140));
        if (ra_ptr(m)) ahead_run(R64(P(m)), 0x180);
        if (ra_ptr(g)) { const uint64_t a = R64(P(g + 0x18)); ahead(a), ahead(a + 0x40); }
    }
    q = RA_NEXT(1);
    if (q) {
        const uint64_t m = R64(P(q + 0x140)), mm = ra_ptr(m) ? R64(P(m)) : 0;
        if (ra_ptr(mm)) { const uint64_t a = R64(P(mm + 0x58)), b = R64(P(mm + 0x10)); ahead(a), ahead(a + 0x40), ahead(b), ahead(b + 0x40); }
    }
#undef RA_NEXT
}
