/* k5_entry.h: the entry hooks' way in (see m1_kernels4.c) */
#pragma once
#define X(n) K5_##n,
enum { K5_EACH(X) K5_COUNT };
#undef X
enum { K5M_OFF, K5M_ON, K5M_COUNT, K5M_TIME, K5M_CHECK, K5M_UNSET };
extern uint8_t k5_mode[K5_COUNT];
int k5_slow(Ctx *c, int k);
#define X(n) int k5_on_##n(Ctx *); void k5n_##n(Ctx *, K5Seg *); void k5r_##n(Ctx *, K5Seg *); void f_##n(Ctx *A64_NOESC);
K5_EACH(X)
#undef X
#define K5_ENTRY(n) (LIKELY(k5_mode[K5_##n] == K5M_ON) ? k5_on_##n(c) : k5_mode[K5_##n] == K5M_OFF ? 0 : k5_slow(c, K5_##n))
