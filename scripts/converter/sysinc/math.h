/* Tester build (scripts/converter): what the lifted C uses of <math.h>; fabsf as the x64 C runtime has it (an inline
   over fabs), so objects come out the same as with the runtime's own header. */
#ifndef AG_SYSINC_MATH_H
#define AG_SYSINC_MATH_H
double __cdecl fabs(double x);
double __cdecl sqrt(double x);
float __cdecl sqrtf(float x);
double __cdecl fma(double x, double y, double z);
float __cdecl fmaf(float x, float y, float z);
double __cdecl round(double x);
double __cdecl floor(double x);
double __cdecl ceil(double x);
double __cdecl trunc(double x);
double __cdecl log(double x);
__inline float __cdecl fabsf(float x) { return (float)fabs(x); }
#endif
