/* Tester build (scripts/converter): clang's <mm_malloc.h> includes <malloc.h> on Windows for the aligned allocator. */
#ifndef AG_SYSINC_MALLOC_H
#define AG_SYSINC_MALLOC_H
#include <stdlib.h>
void *__cdecl _aligned_malloc(size_t size, size_t alignment);
void __cdecl _aligned_free(void *p);
#define _mm_malloc(a, b) _aligned_malloc(a, b)
#define _mm_free(a) _aligned_free(a)
#endif
