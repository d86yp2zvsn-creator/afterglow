/* k5_model.h: what the generated k5 files and m1_kernels4.c share (see m1_kernels4.c) */
#pragma once
#include "nk_simd.h"
#include <stdint.h>
typedef struct K5Seg K5Seg;                        /* one checked call: the two runs, their stores, the fiber of the native one */
void k5n_store(K5Seg *, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi);
void k5r_store(K5Seg *, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi);
uint64_t k5n_load(K5Seg *, uint64_t a, uint32_t n);             /* loads are noted too: an input another thread changed between the runs */
uint64_t k5r_load(K5Seg *, uint64_t a, uint32_t n);
void k5n_loadq(K5Seg *, uint64_t a, uint64_t *q);
void k5r_loadq(K5Seg *, uint64_t a, uint64_t *q);
void k5n_stop(K5Seg *, uint32_t id, uint64_t target);          /* the native run is at an outbound call, or at its end (0) */
void k5r_begin(K5Seg *);                                        /* the native run goes first, to its next stop; its stores are taken back */
void k5r_end(K5Seg *, uint32_t id, uint64_t target);           /* the lifted run is there too: compare */
enum { K5_FZ = 0x01000000, K5_OTHER = 0x06C8FF07 };            /* FPCR: flush to zero; the bits the native bodies do not know */
#define K5_CAT_(a, b) a##b
#define K5_CAT(a, b) K5_CAT_(a, b)
