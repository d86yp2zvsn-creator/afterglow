/* dcx_block_serve: locate one quantum of a KRAK DCX payload for a caller that decodes and re-wraps it. */
#ifndef DCX_BLOCK_SERVE_H
#define DCX_BLOCK_SERVE_H
#include <stddef.h>

#define DCX_BLOCK 0x40000u

/* One shipped block, for a caller that has to decode it first: *src is the stream from its own header
   on, *len how many bytes it takes, *block_len its payload and *is_raw whether it is already raw. */
int dcx_block_source(const unsigned char *dcx, size_t dcx_len, unsigned idx, const unsigned char **src,
                     size_t *len, size_t *block_len, int *is_raw);
#endif
