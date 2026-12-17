/* HOS_NATIVE_DECOMP (on by default; set it to 0 to run the lifted body): the game's Oodle decoder on the host.

   main f_8030ad90 is OodleLZ_Decompress (Oodle 2, linked into main: its error strings name it). Every DCX KRAK file
   of the RomFS (7568 of its 7579 compressed files, 3.17 GB packed, 7.0 GB unpacked) is decoded through it, on the
   thread CR2.Decomp_0 during the load screens. Its arguments, as the game's three call sites pass them:
       x0 compBuf, x1 compBufSize, x2 rawBuf, x3 rawLen, w4 fuzzSafe, w5 checkCRC, w6 verbosity, x7 decBufBase,
       [sp] decBufSize, [sp+8] fpCallback, [sp+16] callbackUserData, [sp+24] decoderMemory,
       [sp+32] decoderMemorySize, [sp+40] threadPhase (w); result x0 = raw bytes decoded, 0 = failed.
   With a lift that has scripts/hooks/speed.txt's two lines for it (BEFORE hos_oodle_before, AFTER hos_oodle_after):
       HOS_NATIVE_DECOMP=1       a Kraken stream is decoded by ooz (hos_kraken_decode) and copied into rawBuf;
                                 anything else runs the lifted body as before: another codec, a callback, a window
                                 that starts before rawBuf, a thread phase other than "all", a CRC check, a stream
                                 ooz refuses (then the lifted decoder gives the game its own answer)
       HOS_NATIVE_DECOMP=verify  the lifted body runs; ooz decodes the same call into host memory and the two are
                                 compared, with the time of each (log lines; nothing the game sees changes)
       HOS_NATIVE_DECOMP_CAPTURE=<folder>  (with verify) each call's compressed bytes, sizes and the lifted output's
                                 hash, for the no-game test (tests\win\native_decomp.cmd --calls <folder>). It is game
                                 data: keep the folder in the work folder, never in git
   The MSVC build takes ooz from AG_OOZ_SRC (scripts/win_build.py), the others from third_party/ooz
   (host/gparam_fx_ooz.cpp). Without ooz the knob says so once and the lifted body runs. ooz is not fuzz safe; the
   game's own call passes fuzzSafe 0 too: the inputs are its own files. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(HOS_HAVE_OOZ)
int64_t hos_kraken_decode(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len);
#endif

enum { MODE_OFF = 0, MODE_ON = 1, MODE_VERIFY = 2 };
enum { PAD = 64 };   /* ooz reads and writes up to 64 bytes past the end of its buffers */
enum { WHY_CALLBACK, WHY_WINDOW, WHY_PHASE, WHY_CRC, WHY_SIZE, WHY_CODEC, WHY_REFUSED, WHY_N };
static const char *const why_name[WHY_N] = {"callback", "window before rawBuf", "thread phase", "CRC check", "size",
                                            "not Kraken", "ooz refused"};
static int mode = -1;
static const char *capture_dir;
static struct {
    uint64_t calls, bytes_in, bytes_out, native_ns, lifted_ns, same, differ, both_failed, captured, captured_bytes;
    uint64_t declined[WHY_N];
    int64_t last_log_ns;
} st;
static volatile long st_lock;

static int knob(void) {
    int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (__builtin_expect(m >= 0, 1)) return m;
    const char *v = getenv("HOS_NATIVE_DECOMP");
    int want = !v ? MODE_ON : !strcmp(v, "1") ? MODE_ON : !strcmp(v, "verify") ? MODE_VERIFY : MODE_OFF;
#if !defined(HOS_HAVE_OOZ)
    if (want) hos_log("decomp: HOS_NATIVE_DECOMP=%s ignored: this build has no ooz (MSVC builds need AG_OOZ_SRC)", v ? v : "unset");
    want = MODE_OFF;
#endif
    int was = -1;
    if (__atomic_compare_exchange_n(&mode, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want) {
        capture_dir = want == MODE_VERIFY ? getenv("HOS_NATIVE_DECOMP_CAPTURE") : NULL;
        hos_log("decomp: OodleLZ_Decompress (main f_8030ad90) %s (HOS_NATIVE_DECOMP=%s)%s%s",
                want == MODE_ON ? "decodes Kraken with ooz on the host" : "runs lifted, checked against ooz", v ? v : "unset",
                capture_dir ? "; calls captured to " : "", capture_dir ? capture_dir : "");
    }
    return __atomic_load_n(&mode, __ATOMIC_RELAXED);
}

static void lock(void) { while (__atomic_exchange_n(&st_lock, 1, __ATOMIC_ACQUIRE)) {} }
static void unlock(void) { __atomic_store_n(&st_lock, 0, __ATOMIC_RELEASE); }

/* a line every 5 s at most, from the decoding thread (st_lock held) */
static void log_stats(int force) {
    const int64_t now = hos_now_ns();
    if (!force && now - st.last_log_ns < 5000000000LL) return;
    st.last_log_ns = now;
    char why[256] = "";
    size_t n = 0;
    for (int i = 0; i < WHY_N; i++)
        if (st.declined[i] && n < sizeof why)
            n += (size_t)snprintf(why + n, sizeof why - n, "%s%s %llu", n ? ", " : "", why_name[i],
                                  (unsigned long long)st.declined[i]);
    if (mode == MODE_ON)
        hos_log("decomp: native: %llu calls, %.1f MB in, %.1f MB out in %.0f ms (%.0f MB/s); lifted: %s",
                (unsigned long long)st.calls, st.bytes_in / 1048576.0, st.bytes_out / 1048576.0, st.native_ns / 1e6,
                st.native_ns ? st.bytes_out / 1048576.0 / (st.native_ns / 1e9) : 0.0, n ? why : "none");
    else
        hos_log("decomp: verify: %llu calls, %.1f MB out; lifted %.0f ms (%.0f MB/s), ooz %.0f ms (%.0f MB/s); "
                "identical %llu, different %llu, both failed %llu; not compared: %s",
                (unsigned long long)st.calls, st.bytes_out / 1048576.0, st.lifted_ns / 1e6,
                st.lifted_ns ? st.bytes_out / 1048576.0 / (st.lifted_ns / 1e9) : 0.0, st.native_ns / 1e6,
                st.native_ns ? st.bytes_out / 1048576.0 / (st.native_ns / 1e9) : 0.0, (unsigned long long)st.same,
                (unsigned long long)st.differ, (unsigned long long)st.both_failed, n ? why : "none");
}

typedef struct {
    uint64_t comp, comp_len, raw, raw_len;
} Call;

/* the call's arguments, or -1 - why it is not a call ooz may take */
static int read_call(Ctx *c, Call *k) {
    const uint64_t sp = c->x[31];
    k->comp = c->x[0], k->comp_len = c->x[1], k->raw = c->x[2], k->raw_len = c->x[3];
    const uint64_t dec_base = c->x[7], callback = G64(sp + 8);
    const uint32_t check_crc = (uint32_t)c->x[5], phase = G32(sp + 40);
    if (callback) return WHY_CALLBACK;
    if (dec_base && dec_base != k->raw) return WHY_WINDOW;
    if (phase != 3) return WHY_PHASE;   /* (OodleLZ_Decode_ThreadPhaseAll: the whole decode in this call) */
    if (check_crc) return WHY_CRC;
    if (!k->comp_len || !k->raw_len || (int64_t)k->comp_len < 0 || k->raw_len > 0x7fffff00u || k->comp_len > 0x7fffff00u)
        return WHY_SIZE;
    return -1;
}

/* per thread: the compressed bytes and ooz's output, each with PAD bytes after it */
typedef struct {
    uint8_t *in, *out;
    size_t in_cap, out_cap;
    /* verify: the call the lifted body is running now */
    int pending, native_ok;
    Call call;
    int64_t native_ret, t_start;
} Scratch;
static __thread Scratch s_t;

#if defined(HOS_HAVE_OOZ)
static uint8_t *grow(uint8_t **p, size_t *cap, size_t need) {
    if (*cap < need) {
        free(*p);
        *cap = need + need / 4;
        *p = (uint8_t *)malloc(*cap);
        if (!*p) *cap = 0;
    }
    return *p;
}
#endif
static void shrink(void) {   /* (a big file's buffers are not kept) */
    if (s_t.in_cap > (32u << 20)) free(s_t.in), s_t.in = NULL, s_t.in_cap = 0;
    if (s_t.out_cap > (32u << 20)) free(s_t.out), s_t.out = NULL, s_t.out_cap = 0;
}

/* ooz into s_t.out: rawLen, or -1 - why */
static int64_t native(const Call *k, int64_t *ns) {
#if defined(HOS_HAVE_OOZ)
    if (!grow(&s_t.in, &s_t.in_cap, k->comp_len + PAD) || !grow(&s_t.out, &s_t.out_cap, k->raw_len + PAD))
        return -1 - WHY_SIZE;
    const int64_t t0 = hos_now_ns();
    memcpy(s_t.in, GP(k->comp), k->comp_len);
    memset(s_t.in + k->comp_len, 0, PAD);
    const int64_t r = hos_kraken_decode(s_t.in, k->comp_len, s_t.out, k->raw_len);
    *ns = hos_now_ns() - t0;
    return r == (int64_t)k->raw_len ? r : r == -2 ? -1 - WHY_CODEC : -1 - WHY_REFUSED;
#else
    (void)k;
    *ns = 0;
    return -1 - WHY_REFUSED;
#endif
}

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

/* HOS_NATIVE_DECOMP_CAPTURE: <folder>\call_<n>.ndc = "NDC1", u64 compLen, rawLen, the lifted result, FNV-1a 64 of the
   lifted output (rawLen bytes), then the compressed bytes. At most 4000 calls / 2 GB. */
static void capture(const Call *k, uint64_t lifted_ret) {
    lock();
    const uint64_t n = st.captured;
    const int room = n < 4000 && st.captured_bytes < (2ull << 30);
    if (room) st.captured++, st.captured_bytes += k->comp_len;
    unlock();
    if (!room) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/call_%05llu.ndc", capture_dir, (unsigned long long)n);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    uint64_t head[4] = {k->comp_len, k->raw_len, lifted_ret,
                        lifted_ret == k->raw_len ? fnv((const uint8_t *)GP(k->raw), k->raw_len) : 0};
    fwrite("NDC1", 1, 4, f);
    fwrite(head, 8, 4, f);
    fwrite(GP(k->comp), 1, k->comp_len, f);
    fclose(f);
}

/* BEFORE f_8030ad90: 1 = decoded here (x0 = rawLen), 0 = the lifted body runs */
int hos_oodle_before(Ctx *A64_NOESC c) {
    const int m = knob();
    if (!m) return 0;
    Call k;
    const int why = read_call(c, &k);
    int64_t ns = 0, r = why >= 0 ? -1 - why : native(&k, &ns);
    if (m == MODE_VERIFY) {
        s_t.pending = why < 0 && r != -1 - WHY_SIZE;
        s_t.call = k;
        s_t.native_ok = r >= 0;
        s_t.native_ret = r;
        if (!s_t.pending) {
            lock();
            st.declined[why >= 0 ? why : WHY_SIZE]++;
            unlock();
        } else {
            lock();
            st.native_ns += (uint64_t)ns;
            unlock();
        }
        s_t.t_start = hos_now_ns();
        return 0;
    }
    if (r < 0) {
        lock();
        st.declined[-1 - r]++;
        log_stats(0);
        unlock();
        shrink();
        return 0;
    }
    memcpy(GP(k.raw), s_t.out, k.raw_len);
    HOS_WRITTEN(GP(k.raw), k.raw_len);
    c->x[0] = k.raw_len;
    lock();
    st.calls++, st.bytes_in += k.comp_len, st.bytes_out += k.raw_len, st.native_ns += (uint64_t)ns;
    log_stats(0);
    unlock();
    shrink();
    return 1;
}

/* the counts now (tests/win/native_decomp_test.c at its end; the game gets a line every 5 s while it decodes) */
void hos_decomp_log_now(void) {
    if (__atomic_load_n(&mode, __ATOMIC_RELAXED) <= MODE_OFF) return;
    lock();
    log_stats(1);
    unlock();
}

/* AFTER f_8030ad90 (verify): the lifted result against ooz's */
void hos_oodle_after(Ctx *A64_NOESC c) {
    if (__atomic_load_n(&mode, __ATOMIC_RELAXED) != MODE_VERIFY || !s_t.pending) return;
    s_t.pending = 0;
    const int64_t lifted_ns = hos_now_ns() - s_t.t_start;
    const Call *k = &s_t.call;
    const uint64_t ret = c->x[0];
    int same = 0, both_failed = 0;
    uint64_t at = 0;
    if (s_t.native_ok && ret == k->raw_len) {
        const uint8_t *g = (const uint8_t *)GP(k->raw);
        same = !memcmp(g, s_t.out, k->raw_len);
        if (!same)
            while (at < k->raw_len && g[at] == s_t.out[at]) at++;
    } else if (!s_t.native_ok && ret == 0) {
        both_failed = 1;
    }
    lock();
    st.calls++, st.bytes_in += k->comp_len, st.bytes_out += ret == k->raw_len ? k->raw_len : 0;
    st.lifted_ns += (uint64_t)lifted_ns;
    if (same) st.same++;
    else if (both_failed) st.both_failed++;
    else if (!s_t.native_ok && s_t.native_ret == -1 - WHY_CODEC) st.declined[WHY_CODEC]++;
    else st.differ++;
    const int show = !same && !both_failed && s_t.native_ret != -1 - WHY_CODEC && st.differ <= 20;
    const uint64_t n = st.calls;
    log_stats(show);
    unlock();
    if (show && s_t.native_ok && ret == k->raw_len)
        hos_log("decomp: verify: call %llu differs: comp %llu bytes, raw %llu bytes, first different byte at %llu",
                (unsigned long long)n, (unsigned long long)k->comp_len, (unsigned long long)k->raw_len,
                (unsigned long long)at);
    else if (show)
        hos_log("decomp: verify: call %llu differs: comp %llu bytes, raw %llu bytes; lifted returned %llu, ooz %s",
                (unsigned long long)n, (unsigned long long)k->comp_len, (unsigned long long)k->raw_len,
                (unsigned long long)ret, s_t.native_ok ? "decoded it" : "refused it");
    if (capture_dir) capture(k, ret);
    shrink();
}
