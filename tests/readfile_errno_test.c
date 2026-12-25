/* host/posix/win32_posix.c ReadFile into an unmapped buffer: FALSE, errno EFAULT, GetLastError 87 (why host/nn_fs.c
   read_at logs errno); at the end: FALSE, ERROR_HANDLE_EOF. Run by tests/test_readfile_errno.py, argv[1] the file. */
#include <windows.h>
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    HANDLE h = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) { printf("open failed\n"); return 1; }
    void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    munmap(p, 4096);
    OVERLAPPED ov = {0};
    DWORD got = 123;
    errno = 0;
    const BOOL ok = ReadFile(h, p, 64, &got, &ov);
    const int en = errno;
    const DWORD err = GetLastError();
    printf("ok %d got %lu errno %d error %lu\n", (int)ok, (unsigned long)got, en, (unsigned long)err);
    if (ok || got || en != EFAULT || err != ERROR_INVALID_PARAMETER) return 1;
    /* (pread returning 0: FALSE with ERROR_HANDLE_EOF and errno untouched, never TRUE with 0 bytes) */
    char b[64];
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    ov.Offset = (DWORD)sz.QuadPart;
    got = 123;
    errno = 0;
    const BOOL ok2 = ReadFile(h, b, sizeof b, &got, &ov);
    const int en2 = errno;
    const DWORD err2 = GetLastError();
    printf("at end: ok %d got %lu errno %d error %lu\n", (int)ok2, (unsigned long)got, en2, (unsigned long)err2);
    CloseHandle(h);
    if (ok2 || got || en2 || err2 != ERROR_HANDLE_EOF) return 1;
    printf("all ok\n");
    return 0;
}
