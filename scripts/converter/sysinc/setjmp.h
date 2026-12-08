/* Tester build (scripts/converter): clang's <intrin.h> declares _setjmp(jmp_buf); the lifted C uses __builtin_setjmp. */
#ifndef AG_SYSINC_SETJMP_H
#define AG_SYSINC_SETJMP_H
typedef struct __declspec(align(16)) { unsigned long long Part[2]; } AG_SETJMP_FLOAT128;
typedef AG_SETJMP_FLOAT128 jmp_buf[16];   /* (x64: 16 x 16 bytes, as the C runtime's) */
#endif
