/* k4_model.h: what the generated k4 files and m1_kernels4.c share (see m1_kernels4.c) */
#pragma once
#include "nk_simd.h"
#include <stdint.h>
typedef struct K4Seg K4Seg;                        /* one checked call: the two runs, their stores, the fiber of the native one */
void k4n_store(K4Seg *, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi);
void k4r_store(K4Seg *, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi);
uint64_t k4n_load(K4Seg *, uint64_t a, uint32_t n);             /* loads are noted too: an input another thread changed between the runs */
uint64_t k4r_load(K4Seg *, uint64_t a, uint32_t n);
void k4n_loadq(K4Seg *, uint64_t a, uint64_t *q);
void k4r_loadq(K4Seg *, uint64_t a, uint64_t *q);
void k4n_stop(K4Seg *, uint32_t id, uint64_t target);          /* the native run is at an outbound call, or at its end (0) */
void k4r_begin(K4Seg *);                                        /* the native run goes first, to its next stop; its stores are taken back */
void k4r_end(K4Seg *, uint32_t id, uint64_t target);           /* the lifted run is there too: compare */
enum { K4_FZ = 0x01000000, K4_OTHER = 0x06C8FF07 };            /* FPCR: flush to zero; the bits the native bodies do not know */
#define K4_CAT_(a, b) a##b
#define K4_CAT(a, b) K4_CAT_(a, b)
