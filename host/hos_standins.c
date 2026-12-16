#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

static void commit_range(uint64_t lo, uint64_t hi) {
    if (!VirtualAlloc(GP(lo), (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE)) {
        const DWORD err = GetLastError();
        hos_log("mem: commit of %#llx bytes at %#llx failed (error %lu)",
                (unsigned long long)(hi - lo), (unsigned long long)lo, err);
    }
}

void hos_commit(uint64_t addr, uint64_t size) {
    if (!size) return;
    const uint64_t lo = addr & ~0xFFFFULL, hi = (addr + size + 0xFFFF) & ~0xFFFFULL;
#ifdef _WIN32
    /* (HOS_IMAGE_FILEVIEW, host/win/image_view.c: the image's copy-on-write view is committed already and cannot be
       committed again; the parts of the range around it are. Its ends are on 64 KB boundaries) */
    extern uint64_t hos_image_view_lo, hos_image_view_hi;
    if (hos_image_view_hi > hos_image_view_lo && lo < hos_image_view_hi && hi > hos_image_view_lo) {
        if (lo < hos_image_view_lo) commit_range(lo, hos_image_view_lo);
        if (hi > hos_image_view_hi) commit_range(hos_image_view_hi, hi);
        return;
    }
#endif
    commit_range(lo, hi);
}

/* (afterglow, windows) what the guest maps is committed on first touch, 64 KB at a time (all at once: ~20 GB of commit
   for ~3 GB used); HOS_EAGER_COMMIT=1 commits it when handed out, as before. Host I/O into it calls hos_commit first. */
static int eager_commit = -1;
void hos_commit_mapped(uint64_t addr, uint64_t size) {
    if (eager_commit < 0) eager_commit = getenv("HOS_EAGER_COMMIT") && atoi(getenv("HOS_EAGER_COMMIT"));
    if (eager_commit) hos_commit(addr, size);
}

#if defined(A64_NO_TBI) && defined(_WIN32)
#include "win/tbi_fix.h"
#endif

static LONG CALLBACK commit_on_touch(EXCEPTION_POINTERS *info) {
    EXCEPTION_RECORD *rec = info->ExceptionRecord;
#if defined(A64_NO_TBI) && defined(_WIN32)
    /* No address mask in this build: a tagged guest address faults here, loses its tag and runs again. Seen
       once a session: f_81adbfa0 at its loop head, x19 (a stack slot whose top byte f_81dcb488's late flag store hit) */
    if (tbi_fix(rec, info->ContextRecord)) {
        static volatile LONG fixed;
        const LONG n = InterlockedIncrement(&fixed);
        if (n <= 32 || !(n & (n - 1)))
            hos_log("tbi: tagged guest address %ld: top byte removed, host pc %p", n, rec->ExceptionAddress);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    if (rec->ExceptionInformation[0] == 8) return EXCEPTION_CONTINUE_SEARCH;   /* (an execute fault: never a commit) */
    const uint8_t *p = (const uint8_t *)rec->ExceptionInformation[1];
    if (p < A64_MEM || p >= A64_MEM + HOS_GUEST_SPACE) {
#if defined(A64_NO_TBI)
        /* A guard of hos.h HOS_GUARD_SIZE: never committed, never retried. Named in the log (the first 8),
           then the crash handler reports it like any other fault. */
        static volatile LONG guard_hits;
        const int below = p >= A64_MEM - HOS_GUARD_SIZE && p < A64_MEM;
        const int above = p >= A64_MEM + HOS_GUEST_SPACE && p < A64_MEM + HOS_GUEST_SPACE + HOS_GUARD_SIZE;
        if ((below || above) && InterlockedIncrement(&guard_hits) <= 8)
            hos_log("mem: guest %s outside the window: guest address %s%#llx (the guard %s it), host pc %p",
                    rec->ExceptionInformation[0] == 1 ? "write" : "read", below ? "-" : "",
                    (unsigned long long)(below ? (uint64_t)(A64_MEM - p) : (uint64_t)(p - A64_MEM)),
                    below ? "below" : "above", rec->ExceptionAddress);
#endif
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const uint64_t guest = (uint64_t)(p - A64_MEM);
    if (guest < 0x100000) return EXCEPTION_CONTINUE_SEARCH;
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof mbi)) return EXCEPTION_CONTINUE_SEARCH;
#ifdef _WIN32
    /* (two threads touched the same granule: the other one committed it meanwhile, so the access is retried) */
    if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) return EXCEPTION_CONTINUE_EXECUTION;
#endif
    if (mbi.State != MEM_RESERVE) return EXCEPTION_CONTINUE_SEARCH;
    static volatile LONG touched;
    if (eager_commit > 0 && InterlockedIncrement(&touched) <= 16)
        hos_log("mem: %#llx committed on first touch (nothing handed it out)", (unsigned long long)guest);
    if (VirtualAlloc(GP(guest & ~0xFFFFULL), 0x10000, MEM_COMMIT, PAGE_READWRITE)) return EXCEPTION_CONTINUE_EXECUTION;
    static volatile LONG failed;
    if (InterlockedIncrement(&failed) <= 4)
        hos_log("mem: commit on first touch at %#llx failed (error %lu): the PC's commit limit?",
                (unsigned long long)guest, GetLastError());
    return EXCEPTION_CONTINUE_SEARCH;
}

static uint64_t peek_guest(uint64_t a) {
    MEMORY_BASIC_INFORMATION mbi;
    if (a >= HOS_GUEST_SPACE - 8 || !VirtualQuery(GP(a), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return 0;
    return G64(a);
}

void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) {
    if (!buf || cap == 0) return;
    buf[0] = 0;
    Ctx *c = hos_thread_ctx(t);
    if (!c) { snprintf(buf, cap, "(no ctx)"); return; }
    int n = snprintf(buf, cap, "lr %#llx", (unsigned long long)c->x[30]);
    uint64_t fp = c->x[29];
    for (int i = 0; i < 40 && fp && !(fp & 15) && n < (int)cap - 24; i++) {
        const uint64_t lr = peek_guest(fp + 8), next = peek_guest(fp);
        if (!lr) break;
        n += snprintf(buf + n, cap - n, " %#llx", (unsigned long long)lr);
        if (next <= fp) break;
        fp = next;
    }
}

void hos_backtrace(void) {
    char bt[1024];
    hos_thread_backtrace(hos_self(), bt, sizeof bt);
    fprintf(stderr, "[hos] guest backtrace: %s\n", bt);
    fflush(stderr);
}

void hos_commit_init(void) {
    AddVectoredExceptionHandler(1, commit_on_touch);
#ifdef _WIN32
    if (eager_commit < 0) eager_commit = getenv("HOS_EAGER_COMMIT") && atoi(getenv("HOS_EAGER_COMMIT"));
    hos_log("mem: guest memory is committed %s", eager_commit ? "as it is handed out (HOS_EAGER_COMMIT)" : "on first touch");
#endif
}

void hos_mem_checkpoint(const char *what) { (void)what; }
int hos_game_cores(void) { return 0; }
int hos_blank_cached_icon(const char *guest, const char *host) { (void)guest; (void)host; return 0; }
int hos_ultrawide_redirect(const char *guest, char *out, size_t cap) { (void)guest; (void)out; (void)cap; return 0; }
uint64_t hos_title_input(uint64_t buttons) { return buttons; }
uint64_t hos_frame_step_buttons(uint64_t buttons) { return buttons; }
int hos_gpu_async(void) { return 0; }
void hos_gpu_submit(int channel_fd, const uint64_t *entries, uint32_t n) {
    (void)channel_fd; (void)entries; (void)n;
}
void hos_gpu_queue_submit(int channel_fd, const uint64_t *entries, uint32_t n, int incr_id) {
    (void)incr_id;
    hos_gpu_submit(channel_fd, entries, n);
}
void hos_host_thread_register_self(const char *name) { (void)name; }
