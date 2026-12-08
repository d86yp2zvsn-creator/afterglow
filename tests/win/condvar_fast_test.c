#include "cv_fast.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static int fails;
static void expect(const char* what, int ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }

static CvFast cf;
static SRWLOCK lock = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static LONG items, produced, consumed, stop;
static const uint64_t CVKEY = 0x84025500;

static DWORD WINAPI consumer(LPVOID arg) {
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&lock);
        while (!items && !stop) {
            cvf_add(&cf, CVKEY);
            SleepConditionVariableSRW(&cv, &lock, INFINITE, 0);
            cvf_remove(&cf, CVKEY);
        }
        if (!items && stop) { ReleaseSRWLockExclusive(&lock); return 0; }
        items--, consumed++;
        ReleaseSRWLockExclusive(&lock);
    }
}

int main(void) {
    cvf_register(&cf, CVKEY);
    expect("fresh key is zero", cvf_zero(&cf, CVKEY));
    cvf_add(&cf, CVKEY), cvf_add(&cf, CVKEY), cvf_add(&cf, CVKEY);
    expect("three waiters tracked", cvf_count(&cf, CVKEY) == 3 && !cvf_zero(&cf, CVKEY));
    cvf_remove(&cf, CVKEY), cvf_remove(&cf, CVKEY), cvf_remove(&cf, CVKEY);
    expect("all waiters left", cvf_zero(&cf, CVKEY) && cvf_count(&cf, CVKEY) == 0);

    uint64_t a = 0, b = 0;
    for (uint64_t k = 0x10000000; k < 0x10010000 && !b; k++) {
        if (!a) a = k;
        else if (cvf_hash(k) == cvf_hash(a)) b = k;
    }
    expect("found two colliding keys", a && b);
    cvf_register(&cf, a);
    cvf_add(&cf, a);
    cvf_add(&cf, b);                       // cannot claim a's slot
    expect("collision keeps A tracked", cvf_count(&cf, a) == 1);
    expect("collision never reports B zero", !cvf_zero(&cf, b));
    cvf_remove(&cf, a);
    expect("A zero after leave", cvf_zero(&cf, a));
    expect("B still not skipped", !cvf_zero(&cf, b));
    cvf_add(&cf, b);
    expect("B claims the free slot", cvf_count(&cf, b) == 1);
    cvf_remove(&cf, b);
    expect("B zero after leave", cvf_zero(&cf, b));

    cvf_register(&cf, CVKEY);
    const int NC = 4, N = 100000;
    HANDLE th[4];
    for (int i = 0; i < NC; i++) th[i] = CreateThread(NULL, 0, consumer, NULL, 0, NULL);
    for (int i = 0; i < N; i++) {
        AcquireSRWLockExclusive(&lock);
        items++, produced++;
        if (!cvf_zero(&cf, CVKEY)) WakeConditionVariable(&cv);
        ReleaseSRWLockExclusive(&lock);
        if ((i & 1023) == 0) Sleep(0);
    }
    AcquireSRWLockExclusive(&lock);
    stop = 1;
    WakeAllConditionVariable(&cv);
    ReleaseSRWLockExclusive(&lock);
    for (int i = 0; i < NC; i++) { WaitForSingleObject(th[i], INFINITE); CloseHandle(th[i]); }
    expect("1P4C: all produced items consumed", produced == N && consumed == N);
    expect("1P4C: waiter index drained", cvf_zero(&cf, CVKEY));

    SRWLOCK tlock = SRWLOCK_INIT;
    CONDITION_VARIABLE tcv = CONDITION_VARIABLE_INIT;
    static CvFast tcf;
    cvf_register(&tcf, 0x84025600);
    AcquireSRWLockExclusive(&tlock);
    cvf_add(&tcf, 0x84025600);
    const BOOL got = SleepConditionVariableSRW(&tcv, &tlock, 50, 0);
    cvf_remove(&tcf, 0x84025600);
    ReleaseSRWLockExclusive(&tlock);
    expect("timed wait times out without a signal", got == 0);
    expect("timed waiter index drained", cvf_zero(&tcf, 0x84025600));

    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
