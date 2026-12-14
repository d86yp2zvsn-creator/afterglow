/* dcx_block_serve: re-wrap a DCX whose payload changed: every shipped quantum is copied, a changed 256 KiB block
   goes out uncompressed as 0xCC 0x06 + raw bytes (0x4C is rejected: the game's Oodle refuses stored quanta). */
#ifndef DCX_BLOCK_SERVE_H
#define DCX_BLOCK_SERVE_H
#include <stddef.h>

#define DCX_BLOCK 0x40000u

/* Called once per block of the payload, in order. Fill dst with the block's `n` raw bytes and return 1 to
   write the block uncompressed, or return 0 to keep the shipped quantum untouched. */
typedef int (*DcxBlockRaw)(unsigned idx, unsigned char *dst, size_t n, void *ud);

/* The new file written to out (the caller frees nothing; `dcx` is left alone). Returns its length, or 0
   when `dcx` is not a KRAK DCX or the output does not fit in out_cap. */
size_t dcx_rewrap_blocks(const unsigned char *dcx, size_t dcx_len, unsigned char *out, size_t out_cap,
                         DcxBlockRaw raw, void *ud);

/* One shipped block, for a caller that has to decode it first: *src is the stream from its own header
   on, *len how many bytes it takes, *block_len its payload and *is_raw whether it is already raw. */
int dcx_block_source(const unsigned char *dcx, size_t dcx_len, unsigned idx, const unsigned char **src,
                     size_t *len, size_t *block_len, int *is_raw);
#endif
