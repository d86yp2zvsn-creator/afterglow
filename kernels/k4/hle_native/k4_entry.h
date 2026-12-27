/* k4_entry.h: the entry hooks' way in (see m1_kernels4.c) */
#pragma once
#define X(n) K4_##n,
enum { K4_EACH(X) K4_COUNT };
#undef X
enum { K4M_OFF, K4M_ON, K4M_COUNT, K4M_TIME, K4M_CHECK, K4M_UNSET };
extern uint8_t k4_mode[K4_COUNT];
int k4_slow(Ctx *c, int k);
#define X(n) int k4_on_##n(Ctx *); void k4n_##n(Ctx *, K4Seg *); void k4r_##n(Ctx *, K4Seg *); void f_##n(Ctx *A64_NOESC);
K4_EACH(X)
#undef X
#define K4_ENTRY(n) (LIKELY(k4_mode[K4_##n] == K4M_ON) ? k4_on_##n(c) : k4_mode[K4_##n] == K4M_OFF ? 0 : k4_slow(c, K4_##n))
