/* Horizon OS layer (HLE of the Nintendo SDK at the nn:: boundary) for a64-kit games.

   An import or SDK function the game calls is a C function `void imp_<mangled name>(Ctx *c)` (HLE(...) below):
   arguments in c->x[0..7], the result in c->x[0]. A symbol with such a definition is hooked both where the game
   imports it and at the sdk's own definition, so lifted SDK code reaching it lands here too (nx_image.py).
   Everything without a definition gets a generated stub that logs its first call and returns 0.

   Guest address map (afterglow: the 64-bit window of a 39-bit process, reserved whole and committed as used):
     0x01000000 - 0x07000000      system region: our own guest objects (main stack, TLS blocks, thread regions)
     0x80000000 - image end       rtld, main, subsdk0, subsdk1, sdk in Eden's layout (hos_image_base, the lift's)
     0x1000000000 - ...           heap (SetMemoryHeapSize), up from 64 GB
     ... - 0x8000000000           address regions (AllocateAddressRegion), down from 512 GB */
#ifndef HOS_H
#define HOS_H
#include "a64.h"
#include "hos_game_api.h"
#include <stdarg.h>
#include <string.h>
#if defined(__aarch64__) && !defined(_MSC_VER)
#define __builtin_ia32_pause() __asm__ __volatile__("yield")   /* (arm64: the spin-wait hint, for host code that names the x86 one) */
#endif

extern int hos_trace;
extern int hos_plt_trace_on;   /* (also in a64.h of a newer lift) the main PLT stubs' trace switch, hos_main.c */
typedef struct HosThread HosThread;
HosThread *hos_self(void);
const char *hos_thread_name(HosThread *t);

#define HLE(sym) \
void _hle_impl_##sym(Ctx *c); \
void imp_##sym(Ctx *c) { \
    static uint32_t _seq = 0; \
    if (hos_trace > 1) { \
        uint32_t _s = __atomic_add_fetch(&_seq, 1, __ATOMIC_RELAXED); \
        hos_log("[HLE DEBUG %03u] [TID %s] %s (lr: %#llx, x0: %#llx, x1: %#llx)", \
                _s, hos_thread_name(hos_self()), #sym, (unsigned long long)c->x[30], \
                (unsigned long long)c->x[0], (unsigned long long)c->x[1]); \
    } \
    _hle_impl_##sym(c); \
} \
void _hle_impl_##sym(Ctx *c)
/* HOS_GAME_VERSION: the game update the address hooks below are for, from the build (build.py reads the main
   module's build id). An update moves the game's functions, so a hook compiles the address of the version it is
   for and the other version's hooks are left out (ENTRY_HOOKs: the address is not in the lift; SPLICE_AFTERs:
   skipped with a note). */
#ifndef HOS_GAME_VERSION
#define HOS_GAME_VERSION 100
#endif
/* ENTRY_HOOK(0x0xxxxxxx) { ... }: runs at the entry of the lifted guest function at that address (8 hex digits),
   with its arguments in c; return 1 when it handled the call (the function then returns at once, x0 is the result),
   0 to run the function as usual. build.py splices the call in: it reads this macro line, copies the chunk that
   holds the lifted function and puts `if (entry_0x<addr>(c)) return;` at its entry. The macro line is what it looks
   for, so a hand-written entry_0x... function is never called (ENTRY_HOOK_SYM: build.py does not splice it). */
#define ENTRY_HOOK(addr) int entry_##addr(Ctx *c)
#define ENTRY_HOOK_SYM(sym) int entry_sym_##sym(Ctx *c)
/* SPLICE_AFTER(0x0xxxxxxx, "text") { ... }: runs inside the lifted guest function at that address, right after the
   first line of its lifted C that contains the text (a game patch in the middle of a function: c holds the guest
   registers there). build.py does not splice this one: add the call to the lifted code by hand, or it never runs.
   One per function. */
#define SPLICE_AFTER(addr, anchor) void splice_##addr(Ctx *c)
/* SPLICE_AFTER_EACH(0x0xxxxxxx, "text") { ... }: the same after every line of that function with the text */
#define SPLICE_AFTER_EACH(addr, anchor) void splice_##addr(Ctx *c)
#define ARG(n) (c->x[n])
#define RET(v) (c->x[0] = (uint64_t)(v))
#define HLE_RETURN(v) do { RET(v); return; } while (0)   /* RET sets x0 only; this also leaves the HLE */
int hos_force_online(void);   /* nn_nifm.c: HOS_FORCE_ONLINE=1, online=real or active local server */
int hos_local_server_init(void);
int hos_local_online_active(void);
int hos_local_frontdoor_port(void);
const uint8_t *hos_local_server_ca(size_t *len);
#define HOS_HANDLE_SIGNALED 0x5E000001u   /* a readable handle whose event starts signaled (host fakes) */
void hos_ipc_service_opened(uint32_t h, const char *name);      /* hos_ipc.c: remember a session's service name */
const char *hos_ipc_service_name(uint32_t h);                   /* hos_ipc.c: recorded name, or "?" */
int hos_ipc_dispatch(uint32_t h, uint32_t cmd, uint8_t *tls);    /* hos_ipc.c: answer a CMIF request (1 = handled) */
#define GP(a) ((void *)A64_PTR(a))           /* host pointer of a guest address */
#define G64(a) (*(uint64_t *)GP(a))
#define G32(a) (*(uint32_t *)GP(a))
#define G8(a) (*(uint8_t *)GP(a))

#define HOS_SYSTEM_BASE 0x01000000ULL
#define HOS_SYSTEM_END 0x07000000ULL
#define HOS_HEAP_BASE 0x1000000000ULL
#define HOS_GUEST_SPACE (1ULL << 39)
/* No-access address space below and above the guest window: [A64_HOST_BASE - 64 GB, A64_HOST_BASE) and
   [A64_HOST_BASE + 512 GB, + 576 GB), i.e. host 0x0FF000000000-0x100000000000 and 0x108000000000-0x109000000000.
   Without the TBI mask (A64_NO_TBI) guest address -X is host A64_HOST_BASE - X: the lower guard takes every
   sign-extended 32-bit value and every NULL-minus-offset up to 64 GB. Reserved, never committed: no memory. */
#define HOS_GUARD_SIZE (64ULL << 30)
#ifndef AFTERGLOW_GAME_LIB
extern const uint64_t hos_image_base, hos_image_end;   /* (gen/hos_image.c) */
extern const uint64_t hos_program_id;                  /* (gen/hos_image.c: main.npdm's) */
extern const char hos_main_build_id[];                 /* (gen/hos_image.c: main's NSO build id, hex) */
#endif
#define HOS_GAME_TITLE "Afterglow"
void hos_commit(uint64_t addr, uint64_t size);         /* (host) guest pages made usable by host APIs */
void hos_commit_mapped(uint64_t addr, uint64_t size);  /* (host) the guest maps them: committed on first touch */
int hos_render_max_h(void);                            /* (hos_render_pct.c) HOS_RENDER_MAX_H: 0 off, else 1082..2160 */
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
void hos_mark_written(const void *p, size_t n);   /* (hos_mem.c: guest memory written by host code, native soft watch) */
#define HOS_WRITTEN(p, n) hos_mark_written((p), (n))
#elif defined(A64_WRITE_TRACK)
void web_mark_written(const void *p, size_t n);   /* (hos/web/win32.c: guest memory written by host code) */
#define HOS_WRITTEN(p, n) web_mark_written((p), (n))
#else
#define HOS_WRITTEN(p, n) ((void)0)
#endif
#ifdef A64_MEM_ZERO
extern uint64_t hos_space_end;   /* web: the guest window ends where the host's own data starts (hos_main.c) */
#define HOS_SPACE_END hos_space_end
#else
#define HOS_SPACE_END 0x8000000000ULL
#endif
#define HOS_TICK_HZ 31250000ULL   /* (afterglow: the Switch 2 counter; the SDK checks it at init) */

/* ---- logging: HOS_TRACE=1 logs every HLE call that uses HOS_TRACE_CALL */
extern int hos_trace;
void hos_log(const char *fmt, ...);
void hos_log_flush(void);
#define HOS_TRACE_CALL(name) do { if (hos_trace) hos_log("%s(%#llx, %#llx, %#llx, %#llx) lr %#llx", name, \
    (unsigned long long)c->x[0], (unsigned long long)c->x[1], (unsigned long long)c->x[2], \
    (unsigned long long)c->x[3], (unsigned long long)c->x[30]); } while (0)
void hos_fatal(Ctx *c, const char *fmt, ...);
/* ---- crash report (host/win/crash.c): HOS_CRASH_REPORT=1 (off by default) writes afterglow_crash.txt on a crash */
extern int hos_crash_on;
void hos_crash_init(const char *build);
void hos_crash_line(const char *line);           /* (hos_log, only when hos_crash_on: the last 200 lines) */
void hos_crash_fatal(Ctx *c, const char *why);   /* (hos_fatal, before it ends the process) */
/* ---- memory report tags (host/win/mem_report.c, with HOS_MEM_REPORT set): a block of ours of 1 MB or more named in the
   report (pointer, size, a name of up to 23 characters, copied); untag before the free. Elsewhere: nothing */
#ifdef _WIN32
void hos_mem_tag(const void *p, uint64_t size, const char *name);
void hos_mem_untag(const void *p);
#else
static inline void hos_mem_tag(const void *p, uint64_t size, const char *name) { (void)p, (void)size, (void)name; }
static inline void hos_mem_untag(const void *p) { (void)p; }
#endif

/* ---- guest memory (hos_mem.c) */
uint64_t hos_sys_alloc(uint64_t size, uint64_t align);     /* zeroed, from the system region, never freed */
uint64_t hos_region_alloc(uint64_t size, uint64_t align);  /* address space above the heap */
void hos_region_free(uint64_t addr);
int hos_query_region(uint64_t addr, uint64_t *base, uint64_t *size);
void hos_mem_init(uint64_t image_end);
extern uint64_t hos_heap_size, hos_heap_used, hos_total_memory, hos_program_size;

/* ---- threads (hos_thread.c) */
typedef struct HosThread HosThread;
HosThread *hos_self(void);
Ctx *hos_ctx(void);
uint64_t hos_thread_guest(HosThread *t);                   /* its nn::os::ThreadType in guest memory */
uint64_t hos_thread_id(HosThread *t);
HosThread *hos_thread_of(uint64_t guest_thread_type);      /* NULL if unknown */
HosThread *hos_thread_create(uint64_t guest_tt, uint64_t entry, uint64_t arg, uint64_t stack, uint64_t stack_size,
                             int priority, int core);
void hos_thread_start(HosThread *t);
void hos_thread_join(HosThread *t);
void hos_thread_destroy(HosThread *t);
void hos_thread_set_name(HosThread *t, const char *name);
void hos_thread_pin(void *h, const char *name);   /* HOS_PIN: host CPU affinity by thread name */
int hos_game_cores(void);   /* totk_cores.c: HOS_GAME_CORES, or 0 */
const char *hos_thread_name(HosThread *t);
void hos_thread_affinity(HosThread *t, int ideal, uint64_t mask);
uint64_t hos_thread_mask(HosThread *t);
int hos_thread_priority(HosThread *t, int set, int value);
int hos_thread_core(HosThread *t);
int hos_cores(void);
/* virtual cores (hos_thread.c, HOS_VCORES=1): a guest thread gives its core up for a block (hos_vcore_away: 1 if it
   held one) and takes one again after it (hos_vcore_back); checkpoints hand it to a better waiter that asked */
int hos_vcores_on(void);
int hos_vcore_away(void);
void hos_vcore_back(void);
void hos_vcore_checkpoint(void);
extern int hos_vcore_active;
/* (HOS_VCORES off: one relaxed global load, no call. hos_thread.c sets it when the switch is read.) */
static inline void hos_vcore_checkpoint_fast(void) {
    if (__builtin_expect(__atomic_load_n(&hos_vcore_active, __ATOMIC_RELAXED), 0)) hos_vcore_checkpoint();
}
void hos_vcore_yield(void);
int hos_cv_sleep(void *cv, void *srw_lock, unsigned ms);   /* SleepConditionVariableSRW (exclusive) for guest threads */
void hos_thread_boost(int level);
void hos_thread_stack(HosThread *t, uint64_t *addr, uint64_t *size);
uint64_t *hos_tls_slots(HosThread *t);                     /* nn::os TLS slot values */
#define HOS_TLS_SLOTS 32
Ctx *hos_boot_main_thread(uint64_t stack_size);           /* the calling host thread becomes the guest main thread */
/* the kernel side: Horizon handles and blocking for hos_svc.c's arbitration */
uint32_t hos_thread_handle(HosThread *t);
HosThread *hos_thread_by_handle(uint32_t h);
int hos_thread_prio(HosThread *t);
void hos_thread_wait(HosThread *t, int64_t timeout_ns, int *timed_out);   /* < 0: forever */
void hos_thread_wake(HosThread *t);
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t obj);
void hos_thread_clear_wait(HosThread *t);
const char *hos_thread_get_wait(HosThread *t, uint64_t *out_obj);
/* HOS_HANDOFF_STATS=1 (diagnostic, hos_thread.c, printed with HOS_PROFILE): per thread the time blocked by wait kind,
   signal-to-running latency, spun sleeps, core numbers; global lock and multi-wait counters (HWS_*) */
int hos_ws_on(void);
void hos_ws_begin(const char *what, int work);   /* a region of the calling thread (work: busy, not blocked) */
void hos_ws_end(void);
void hos_ws_wake(const char *what, int64_t lat_ns);   /* the calling thread ran lat_ns after its signal / hand-off */
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters);   /* a spin before a sleep: found it or not */
void hos_ws_spin_lost(const char *what);   /* a spin that found it, and the thread slept anyway (another took it) */
void hos_ws_part(const char *what, int64_t ns);   /* a kind of wait inside the one counted already: listed, not added */
enum { HWS_KLOCK_WAIT, HWS_KLOCK_HOLD, HWS_KERNEL_HANDOFF, HWS_MWLOCK_WAIT, HWS_MW_POKE, HWS_MW_EMPTY_WAKE,
       HWS_MW_REPOLL, HWS_MW_FOUND_BY_REPOLL, HWS_MUTEX_WAKEALL, HWS_MUTEX_BARRED, HWS_MUTEX_BARRED_WAIT, HWS_COUNT };
void hos_ws_count(int which, int64_t ns);
void hos_ws_core(HosThread *t, int core);   /* the calling thread was told this core number */
void hos_handoff_report(double wall_ns);
/* HOS_SYNC_STATS=1 (diagnostic, nn_os_sync.c, printed with HOS_PROFILE): per-HLE counts and inclusive __rdtsc deltas */
enum HosSyncStat {
    HSS_RD_ACQUIRE, HSS_RD_TRY, HSS_RD_RELEASE, HSS_WR_ACQUIRE, HSS_WR_TRY, HSS_WR_RELEASE,
    HSS_MUTEX_LOCK, HSS_MUTEX_TRY, HSS_MUTEX_UNLOCK,
    HSS_CV_WAIT, HSS_CV_TIMED_WAIT, HSS_CV_SIGNAL, HSS_CV_BROADCAST,
    HSS_YIELD, HSS_KARB_LOCK, HSS_KARB_UNLOCK, HSS_KWAIT_KEY, HSS_KSIGNAL_KEY,
    HSS_KWAIT_ADDR, HSS_KSIGNAL_ADDR, HSS_COUNT
};
int hos_sync_stats_on(void);
uint64_t hos_sync_rdtsc(void);
void hos_sync_stat(int which, uint64_t cycles);
void hos_sync_stats_report(void);
/* HOS_SETJMP_STATS=1 (diagnostic, hos_setjmp.c, printed with HOS_PROFILE): setjmp owner calls, longjmps, v8 slots */
void hos_setjmp_report(double wall_ns);
int hos_parallel_on(void);   /* HOS_PARALLEL=1 (prototype, THREADS.md 12): a release wakes only who can go on */
Ctx *hos_thread_ctx(HosThread *t);
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap);
void hos_threads_dump(void);

/* ---- for host-side devices: game files by guest path (nn_fs.c), guest events (nn_os_sync.c) */
int hos_fs_host_path(const char *guest, char *out, size_t cap);
void hos_event_signal(uint64_t guest_event);

/* ---- videos (movie_mf.c): a video file read as compressed samples or as decoded NV12 frames */
typedef struct MovieReader MovieReader;
MovieReader *movie_reader_open(const char *host_path, int decoded, int *width, int *height, int64_t *duration_us);
/* compressed: the next sample into dst; its size, 0 at the end, -1 on an error or if it does not fit */
int movie_reader_sample(MovieReader *r, void *dst, int cap, int64_t *time_us);
/* decoded: the next frame as NV12 (width x height luma rows of `width` bytes, then the interleaved chroma rows);
   1, or 0 at the end */
int movie_reader_frame(MovieReader *r, uint8_t *dst, int64_t *time_us);
void movie_reader_close(MovieReader *r);
uint32_t movie_reader_codec(MovieReader *r);   /* the stream's FourCC: 'VP90', 'VP80', 'H264', ... */

/* ---- time */
uint64_t hos_ticks(void);
void hos_sleep_ns(int64_t ns);
int64_t hos_now_ns(void);
int hos_movie_catchup_enabled(void);
int64_t hos_vi_presents(void);   /* (nn_vi.c: frames presented so far, the vi clock of the log's `vi:` lines) */

/* ---- sync model */
int hos_sync_is_host_object(uint64_t addr);
/* hos_svc.c: the kernel side of svcArbitrateLock / ArbitrateUnlock / WaitProcessWideKeyAtomic / SignalProcessWideKey
   on a guest word (Horizon's mutex word: owner handle, bit 30 = waiters), for HOS_MUTEX_FAST (nn_os_sync.c) */
uint32_t hos_kernel_arbitrate_lock(uint32_t owner, uint64_t mutex, uint32_t tag);
uint32_t hos_kernel_arbitrate_unlock(uint64_t mutex);
uint32_t hos_kernel_wait_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout_ns);   /* < 0: forever */
void hos_kernel_signal_key(uint64_t key, int32_t count);                                       /* <= 0: all */
#endif
