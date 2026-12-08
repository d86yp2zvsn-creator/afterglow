/* Windows host test for host/win/log_async.h, the host log's writer thread: it is used when stderr is a console or a
   pipe (a launcher that reads the log), and stays off for a file, NUL and HOS_LOG_SYNC=1. Each case runs this program
   again as a child with its stderr on a pipe (or a file / NUL) and reads what arrives:
   - pipe: the writer is on, and every line arrives in order (more lines than the 2048-line queue);
   - pipe + HOS_LOG_SYNC=1, a disk file, NUL: the writer is off, and every line arrives;
   - pipe + a crash: the child stops the writer thread, queues lines, then crashes; the crash filter writes the queued
     lines into the pipe (nothing lost), and the child ends with the access violation.
   No game, no image.

   Build and run from the repo root after scripts\win_env.cmd:
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0
       tests/win/test_log_async.c -fuse-ld=lld -o <folder>\test_log_async.exe
     <folder>\test_log_async.exe
   Prints PASS / FAIL per check and exits 0 only when all pass. */
#include "../../host/win/log_async.h"
#include <tlhelp32.h>

static void say(const char *line) {   /* as hos_log: the queue, else straight to stderr */
    if (log_queue(line)) return;
    fputs(line, stderr);
    fflush(stderr);
}

/* ---- the child ---- */
static LONG WINAPI quiet(EXCEPTION_POINTERS *e) { (void)e; return EXCEPTION_EXECUTE_HANDLER; }   /* (no error box) */

static HANDLE writer_thread(void) {   /* the "hos log" thread, by its description */
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te = {sizeof te};
    HANDLE found = NULL;
    for (BOOL ok = Thread32First(snap, &te); ok && !found; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != GetCurrentProcessId()) continue;
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        PWSTR d = NULL;
        if (h && SUCCEEDED(GetThreadDescription(h, &d)) && d && !wcscmp(d, L"hos log")) found = h;
        else if (h) CloseHandle(h);
        if (d) LocalFree(d);
    }
    CloseHandle(snap);
    return found;
}

static int child(int argc, char **argv) {
    char line[64];
    if (argc >= 3 && !strcmp(argv[1], "lines")) {
        const int n = atoi(argv[2]);
        for (int i = 0; i < n; i++) {
            snprintf(line, sizeof line, "line %05d\n", i);
            say(line);
        }
        log_flush();
        printf("async=%ld\n", (long)log_async);
        fflush(stdout);
        return 0;
    }
    if (!strcmp(argv[1], "crash")) {
        SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
        SetUnhandledExceptionFilter(quiet);   /* (before the first line: the log's crash filter chains to it) */
        say("first\n");
        printf("async=%ld\n", (long)log_async);
        fflush(stdout);
        if (log_async <= 0) return 2;
        /* stop the writer while it sleeps with no lock held: the queue empty and written, then a pause */
        for (;;) {
            AcquireSRWLockExclusive(&log_lock);
            const int left = log_count;
            ReleaseSRWLockExclusive(&log_lock);
            if (!left) break;
            Sleep(1);
        }
        AcquireSRWLockExclusive(&log_write_lock);
        ReleaseSRWLockExclusive(&log_write_lock);
        HANDLE w = writer_thread();
        if (!w) return 3;
        for (int tries = 0;; tries++) {
            Sleep(50);
            SuspendThread(w);
            if (TryAcquireSRWLockExclusive(&log_lock)) {
                const int free_write = TryAcquireSRWLockExclusive(&log_write_lock);
                if (free_write) ReleaseSRWLockExclusive(&log_write_lock);
                ReleaseSRWLockExclusive(&log_lock);
                if (free_write) break;
            }
            ResumeThread(w);
            if (tries == 100) return 4;
        }
        for (int i = 0; i < 100; i++) {
            snprintf(line, sizeof line, "queued %03d\n", i);
            say(line);
        }
        AcquireSRWLockExclusive(&log_lock);
        const int queued = log_count;
        ReleaseSRWLockExclusive(&log_lock);
        printf("queued=%d\n", queued);
        fflush(stdout);
        *(volatile int *)(uintptr_t)8 = 1;   /* the crash */
        return 5;
    }
    return 1;
}

/* ---- the parent ---- */
typedef struct {
    char err[1 << 17], out[256];
    DWORD code;
} Result;

static void read_all(HANDLE h, char *buf, size_t cap) {   /* (without the \r the C runtime's text mode adds) */
    size_t n = 0, k = 0;
    DWORD got;
    while (n + 1 < cap && ReadFile(h, buf + n, (DWORD)(cap - 1 - n), &got, NULL) && got) n += got;
    for (size_t i = 0; i < n; i++)
        if (buf[i] != '\r') buf[k++] = buf[i];
    buf[k] = 0;
}

/* runs this program with `args`; its stderr on a pipe (to_file NULL), or on the file / device `to_file` */
static int run(const char *args, const char *to_file, const char *sync_env, Result *r) {
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE err_r = NULL, err_w = NULL, out_r, out_w;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) return 0;
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    if (to_file) {
        err_w = CreateFileA(to_file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
        if (err_w == INVALID_HANDLE_VALUE) return 0;
    } else {
        if (!CreatePipe(&err_r, &err_w, &sa, 0)) return 0;
        SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    }
    char exe[MAX_PATH], cmd[MAX_PATH + 64];
    GetModuleFileNameA(NULL, exe, sizeof exe);
    snprintf(cmd, sizeof cmd, "\"%s\" %s", exe, args);
    STARTUPINFOA si = {sizeof si};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    PROCESS_INFORMATION pi;
    SetEnvironmentVariableA("HOS_LOG_SYNC", sync_env);
    const BOOL ok = CreateProcessA(exe, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    SetEnvironmentVariableA("HOS_LOG_SYNC", NULL);
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) return 0;
    r->err[0] = 0;
    if (err_r) read_all(err_r, r->err, sizeof r->err), CloseHandle(err_r);
    read_all(out_r, r->out, sizeof r->out);
    CloseHandle(out_r);
    WaitForSingleObject(pi.hProcess, 30000);
    GetExitCodeProcess(pi.hProcess, &r->code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (to_file && strcmp(to_file, "NUL")) {
        HANDLE f = CreateFileA(to_file, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (f != INVALID_HANDLE_VALUE) read_all(f, r->err, sizeof r->err), CloseHandle(f);
        DeleteFileA(to_file);
    }
    return 1;
}

static int lines_in_order(const char *text, const char *fmt, int from, int n) {   /* the n lines, in order, nothing between */
    char want[64];
    const char *p = text;
    for (int i = from; i < from + n; i++) {
        snprintf(want, sizeof want, fmt, i);
        if (strncmp(p, want, strlen(want))) return 0;
        p += strlen(want);
    }
    return *p == 0;
}

static int failed;
static void check(int ok, const char *what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failed = 1;
}

int main(int argc, char **argv) {
    if (argc >= 2) return child(argc, argv);
    static Result r;
    char tmp[MAX_PATH];
    GetTempPathA(sizeof tmp, tmp);
    strncat(tmp, "test_log_async.err.txt", sizeof tmp - strlen(tmp) - 1);

    check(run("lines 3000", NULL, NULL, &r) && r.code == 0, "pipe: the child ran");
    check(!strcmp(r.out, "async=1\n"), "pipe: the writer thread is on");
    check(lines_in_order(r.err, "line %05d\n", 0, 3000), "pipe: all 3000 lines arrive, in order (more than the queue holds)");

    check(run("lines 10", NULL, "1", &r) && r.code == 0 && !strcmp(r.out, "async=0\n"),
          "pipe + HOS_LOG_SYNC=1: the writer is off");
    check(lines_in_order(r.err, "line %05d\n", 0, 10), "pipe + HOS_LOG_SYNC=1: all lines arrive");

    check(run("lines 10", tmp, NULL, &r) && r.code == 0 && !strcmp(r.out, "async=0\n"), "file: the writer is off");
    check(lines_in_order(r.err, "line %05d\n", 0, 10), "file: all lines are in the file");

    check(run("lines 10", "NUL", NULL, &r) && r.code == 0 && !strcmp(r.out, "async=0\n"), "NUL: the writer is off");

    check(run("crash", NULL, NULL, &r), "crash: the child ran");
    printf("crash child: exit %#lx, stdout: %s", (unsigned long)r.code, r.out);
    check(r.code == (DWORD)EXCEPTION_ACCESS_VIOLATION, "crash: the child ended with the access violation");
    check(strstr(r.out, "async=1\n") && strstr(r.out, "queued=100\n"),
          "crash: the writer was on and stopped, 100 lines still queued at the crash");
    check(!strncmp(r.err, "first\n", 6) && lines_in_order(r.err + 6, "queued %03d\n", 0, 100),
          "crash: the crash filter wrote every queued line into the pipe, in order");

    printf("%s\n", failed ? "FAILED" : "ALL PASSED");
    return failed;
}
