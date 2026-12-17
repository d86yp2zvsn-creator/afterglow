/* gparam_fx_ooz.cpp: the C door to the vendored Kraken decoder (third_party/ooz, powzix, GPLv3).

   The decoder is C++ and the host is C, so this file is the whole C++ side: two entry points, and the
   allocation operators the decoder's (unused) command-line half references. Nothing here uses the C++
   runtime otherwise, so the game still links with clang and no libstdc++. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int Kraken_Decompress(const unsigned char *src, size_t src_len, unsigned char *dst, size_t dst_len);

/* win_msvc links ooz.lib, whose host/win/hos_kraken.cpp defines hos_kraken_decode already */
#if !defined(_MSC_VER)
struct KrakenDecoder;
/* kraken.cpp keeps KrakenDecoder to itself: these are its first two fields */
struct KrakenDecoderStep { int src_used, dst_used; };
KrakenDecoder *Kraken_Create();
bool Kraken_DecodeStep(KrakenDecoder *dec, unsigned char *dst_start, int offset, size_t dst_bytes_left,
                       const unsigned char *src, size_t src_bytes_left);

static thread_local KrakenDecoder *t_dec;
/* Same contract and walk as host/win/hos_kraken.cpp: dst_len, -1 (refused) or -2 (not Kraken); both buffers need
   64 bytes after their end. */
extern "C" int64_t hos_kraken_decode(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    if (dst_len > 0x7fffff00u) return -1;
    if (!t_dec && !(t_dec = Kraken_Create())) return -1;
    KrakenDecoderStep *step = (KrakenDecoderStep *)t_dec;
    step->src_used = step->dst_used = 0;
    size_t got = 0;
    while (got < dst_len) {
        uint8_t *base = dst;
        int at = (int)got;
        if ((got & 0x3FFFF) == 0) {
            if (src_len < 2 || (src[0] & 0x0F) != 0x0C) return -1;
            const int stored = (src[0] >> 6) & 1, codec = src[1] & 0x7F;
            if (!stored && codec != 6) return -2;
            if ((src[0] & 0x80) && codec == 6) base = dst + got, at = 0;
        }
        if (!Kraken_DecodeStep(t_dec, base, at, dst_len - got, src, src_len) || step->src_used <= 0 ||
            (size_t)step->src_used > src_len || step->dst_used <= 0 || (size_t)step->dst_used > dst_len - got)
            return -1;
        src += step->src_used, src_len -= (size_t)step->src_used, got += (size_t)step->dst_used;
    }
    return src_len == 0 ? (int64_t)got : -1;
}
#endif

/* kraken.cpp: "The decompressor will write outside of the target buffer" -- SAFE_SPACE bytes of it */
#define OOZ_SAFE_SPACE 64

extern "C" int gparam_fx_ooz_decode(const unsigned char *src, size_t src_len, unsigned char *dst, size_t dst_len) {
    unsigned char *buf;
    int n;
    if (!src_len || !dst_len || dst_len > (size_t)-1 - OOZ_SAFE_SPACE) return -1;
    buf = (unsigned char *)malloc(dst_len + OOZ_SAFE_SPACE);
    if (!buf) return -1;
    n = Kraken_Decompress(src, src_len, buf, dst_len);
    if (n == (int)dst_len) memcpy(dst, buf, dst_len);
    free(buf);
    return n == (int)dst_len ? 0 : -1;
}

/* The decoder's command-line half allocates through these (dead code for us), and defining them here
   keeps libstdc++ out of the game's link. */
void *operator new(size_t n) { return malloc(n); }
void *operator new[](size_t n) { return malloc(n); }
void operator delete(void *p) noexcept { free(p); }
void operator delete[](void *p) noexcept { free(p); }
void operator delete(void *p, size_t) noexcept { free(p); }
void operator delete[](void *p, size_t) noexcept { free(p); }
