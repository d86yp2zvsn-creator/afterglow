/* Tester build (scripts/converter): what the lifted C uses of <stdlib.h> (allocators as the C runtime declares them). */
#ifndef AG_SYSINC_STDLIB_H
#define AG_SYSINC_STDLIB_H
#include <stddef.h>
__declspec(allocator) __declspec(restrict) void *__cdecl calloc(size_t count, size_t size);
__declspec(allocator) __declspec(restrict) void *__cdecl malloc(size_t size);
void __cdecl free(void *p);
__declspec(noreturn) void __cdecl abort(void);
#endif
