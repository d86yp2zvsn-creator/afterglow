/* The host log's writer thread on Windows (included by hos_thread.c; a header so build.py does not compile it alone).
   hos_log queues each line and a "hos log" thread writes them to stderr in batches, so a guest thread that logs does
   not wait for the console or the reader of a pipe. Used when stderr is a console or a pipe (a launcher that reads the
   log, e.g. into afterglow_log.txt); a file, NUL or no stderr stays synchronous, as does HOS_LOG_SYNC=1.
   Lines are not lost on the way out:
   - hos_fatal calls log_flush (synchronous) before it writes the FATAL line;
   - a crash runs log_crash_filter (an unhandled-exception filter), which writes what is still queued with WriteFile;
   - an exit through svcExitProcess or the window's close calls hos_log_flush;
   - HOS_CRASH_REPORT=1 also keeps the last lines in crash.c's ring (hos_log adds each line there before it queues).
   A kill (TerminateProcess) loses what is still queued, at most the lines of the last few milliseconds. */
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* stderr a console or a pipe: the writer thread */
static int log_async_target(HANDLE h) {
    DWORD mode;
    if (!h || h == INVALID_HANDLE_VALUE) return 0;
    return GetConsoleMode(h, &mode) || GetFileType(h) == FILE_TYPE_PIPE;
}
static SRWLOCK log_lock = SRWLOCK_INIT, log_write_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE log_cv = CONDITION_VARIABLE_INIT;
static char *log_q[2048];
static int log_head, log_count;
static volatile LONG log_async = -1;

static int log_take_locked(char **out) {
    int n = 0;
    while (log_count) {
        out[n++] = log_q[log_head];
        log_head = (log_head + 1) % 2048;
        log_count--;
    }
    return n;
}

static void log_write(char **lines, int n) {
    for (int i = 0; i < n; i++) {
        fputs(lines[i], stderr);
        free(lines[i]);
    }
    fflush(stderr);
}

static DWORD WINAPI log_main(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos log");   /* (HOS_PROFILE names host threads by it) */
    (void)p;
    static char *batch[2048];
    for (;;) {
        AcquireSRWLockExclusive(&log_lock);
        while (!log_count) SleepConditionVariableSRW(&log_cv, &log_lock, INFINITE, 0);
        ReleaseSRWLockExclusive(&log_lock);
        /* (the write lock first, as log_flush takes them: taken the other way round, a full queue's log_flush and this
           thread each held the lock the other waited for, and every thread that logged stopped there) */
        AcquireSRWLockExclusive(&log_write_lock);
        AcquireSRWLockExclusive(&log_lock);
        const int n = log_take_locked(batch);   /* (0 if a log_flush took them meanwhile) */
        ReleaseSRWLockExclusive(&log_lock);
        log_write(batch, n);
        ReleaseSRWLockExclusive(&log_write_lock);
    }
}

static void log_flush(void) {
    if (log_async <= 0) return;
    static char *batch[2048];
    AcquireSRWLockExclusive(&log_write_lock);
    AcquireSRWLockExclusive(&log_lock);
    const int n = log_take_locked(batch);
    ReleaseSRWLockExclusive(&log_lock);
    log_write(batch, n);
    ReleaseSRWLockExclusive(&log_write_lock);
}

static LPTOP_LEVEL_EXCEPTION_FILTER log_prev_filter;

static LONG WINAPI log_crash_filter(EXCEPTION_POINTERS *e) {
    if (TryAcquireSRWLockExclusive(&log_write_lock)) {
        if (TryAcquireSRWLockExclusive(&log_lock)) {
            HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
            while (log_count) {
                const char *line = log_q[log_head];
                DWORD written;
                WriteFile(err, line, (DWORD)strlen(line), &written, NULL);
                log_head = (log_head + 1) % 2048;
                log_count--;
            }
            ReleaseSRWLockExclusive(&log_lock);
        }
        ReleaseSRWLockExclusive(&log_write_lock);
    }
    return log_prev_filter ? log_prev_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}

static int log_queue(const char *line) {
    if (log_async < 0) {
        AcquireSRWLockExclusive(&log_lock);
        if (log_async < 0) {
            int on = !getenv("HOS_LOG_SYNC") && log_async_target(GetStdHandle(STD_ERROR_HANDLE));
            if (on && !CreateThread(NULL, 0, log_main, NULL, 0, NULL)) on = 0;
            if (on) log_prev_filter = SetUnhandledExceptionFilter(log_crash_filter);
            log_async = on;
        }
        ReleaseSRWLockExclusive(&log_lock);
    }
    if (!log_async) return 0;
    char *s = _strdup(line);
    if (!s) return 0;
    AcquireSRWLockExclusive(&log_lock);
    if (log_count < 2048) {
        log_q[(log_head + log_count) % 2048] = s;
        log_count++;
        ReleaseSRWLockExclusive(&log_lock);
        WakeConditionVariable(&log_cv);
        return 1;
    }
    ReleaseSRWLockExclusive(&log_lock);
    free(s);
    log_flush();
    return 0;
}
