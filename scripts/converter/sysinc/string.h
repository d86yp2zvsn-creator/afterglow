/* Tester build (scripts/converter): what the lifted C uses of <string.h>, so no C runtime headers are needed there. */
#ifndef AG_SYSINC_STRING_H
#define AG_SYSINC_STRING_H
#include <stddef.h>
void *__cdecl memcpy(void *dst, const void *src, size_t n);
void *__cdecl memmove(void *dst, const void *src, size_t n);
void *__cdecl memset(void *dst, int c, size_t n);
int __cdecl memcmp(const void *a, const void *b, size_t n);
size_t __cdecl strlen(const char *s);
int __cdecl strcmp(const char *a, const char *b);
#endif
