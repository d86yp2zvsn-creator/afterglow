/* host/win/crash.c without the game (tests/win/crash_report.py): logs through the hook, keeps an account-name marker
   on the stack and the heap, then crashes as argv[1] says: av | fatal | abort | overflow | clean (no crash).
   No Windows error box or debugger prompt: the last exception filter ends the process quietly. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- what crash.c takes from the host ---- */
static Ctx test_ctx;
HosThread *hos_self(void) { return (HosThread *)(uintptr_t)0x1000; }
Ctx *hos_ctx(void) { return &test_ctx; }
const char *hos_thread_name(HosThread *t) { (void)t; return "TestThread"; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; snprintf(buf, cap, "lr 0x80001111 0x80002222"); }
size_t hos_thread_crash_text(char *out, size_t cap, const HosThread *crashing) { (void)out, (void)cap, (void)crashing; return 0; }
void hos_log(const char *fmt, ...) {   /* (as hos_thread.c's: the hook, then the line) */
    char buf[1024], line[1100];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    snprintf(line, sizeof line, "[hos TestThread] %s\n", buf);
    if (hos_crash_on) hos_crash_line(line);
    fputs(line, stderr);
}

/* ---- three stand-ins for lifted functions, in the table crash.c reads (distinct bodies: no folding) ---- */
static volatile int sink;
__attribute__((noinline)) static void lifted_a(Ctx *A64_NOESC c) { sink += (int)c->x[0] * 3; }
__attribute__((noinline)) static void lifted_crash(Ctx *A64_NOESC c) {
    sink += (int)c->x[1];
    *(volatile int *)(uintptr_t)0x10 = sink;   /* (a write to address 0x10) */
    sink += 7;
}
__attribute__((noinline)) static void lifted_b(Ctx *A64_NOESC c) { sink -= (int)c->x[2] * 5; }
const uint32_t a64_fn_count = 3;
const uint32_t a64_fn_addr[3] = {0x80123000, 0x80123450, 0x80124000};
const A64Fn a64_fn_ptr[3] = {lifted_a, lifted_crash, lifted_b};
const AfterglowGameApi *afterglow_game_api_ptr;   /* no game library: hos_paths.h falls back to the exe */

static LONG WINAPI end_quietly(EXCEPTION_POINTERS *e) { (void)e; return EXCEPTION_EXECUTE_HANDLER; }
static int deep(int n) {
    volatile char pad[4096];
    pad[n & 4095] = (char)n;
    return deep(n + 1) + pad[0];
}

int main(int argc, char **argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    SetUnhandledExceptionFilter(end_quietly);   /* (under crash.c's filter, which calls it after its report) */
    const char *step = argc > 1 ? argv[1] : "";
    test_ctx.x[29] = 0x7000, test_ctx.x[30] = 0x80001111, test_ctx.x[31] = 0x7ff0;
    hos_crash_init("test-build-7");
    volatile char on_stack[64];
    const char *marker = "ACCOUNT-MARKER-on-the-stack";
    for (size_t i = 0; i <= strlen(marker); i++) on_stack[i] = marker[i];
    char *volatile on_heap = malloc(64);
    strcpy(on_heap, "ACCOUNT-MARKER-on-the-heap");
    for (int i = 0; i < 246; i++) hos_log("line %03d", i);
    const char *user = getenv("USERNAME"), *code = getenv("HOS_NPLN_CODE"), *name = getenv("DUSK_ONLINE_NAME");
    hos_log("hos: user folder C:\\Users\\%s\\Afterglow\\user", user ? user : "?");
    hos_log("account: network service account id %#llx (HOS_NSA_ID)", 0x1234abcd5678ULL);
    hos_log("npln: sign-in with code %s", code ? code : "?");
    hos_log("online: player %s", name ? name : "?");
    const char *share = getenv("EDEN_NX2_DUSK_SHARE"), *server = getenv("EDEN_NX2_ONLINE_SERVER");
    const char *roam = getenv("EDEN_APPDATA_ROAMING");
    hos_log("online: share %s, server %s, app data %s", share ? share : "?", server ? server : "?", roam ? roam : "?");
    Ctx c = {0};
    volatile A64Fn crash = lifted_crash, other = lifted_a;
    other(&c);
    if (!strcmp(step, "clean")) return 0;
    if (!strcmp(step, "av")) crash(&c);
    if (!strcmp(step, "fatal")) {
        hos_crash_fatal(&test_ctx, "trap at 0x80123458 (insn d4200000)");
        ExitProcess(3);
    }
    if (!strcmp(step, "abort")) abort();
    if (!strcmp(step, "overflow")) return deep(0);
    lifted_b(&c);
    return 2;
}
