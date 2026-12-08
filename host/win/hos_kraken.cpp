// (afterglow) ooz's Kraken decoder for host/hos_decomp.c (HOS_NATIVE_DECOMP). Not part of build.py's host files:
// scripts/win_build.py ooz() compiles this file into <work>\deps\ooz\ooz.lib with -I AG_OOZ_SRC. ooz (Powzix,
// GPL-3.0-or-later) is compiled in unmodified, its kraken.cpp, lzna.cpp and bitknit.cpp in one unnamed namespace: none
// of its names (error, load_file, MallocAligned ...) meets the host's or a library's, and what the decoder does not use
// (its main, file loading, the dll loader) is not emitted, so the C++ runtime is not needed.
#include <sdkddkver.h>
#include <windows.h>
#include <assert.h>
#include <intrin.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <tchar.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Weverything"
#define main ooz_main
namespace {
#include "kraken.cpp"
#include "lzna.cpp"
#include "bitknit.cpp"
}
#undef main
#pragma clang diagnostic pop

static thread_local KrakenDecoder *t_dec;

// src_len bytes of an Oodle stream into dst_len bytes: dst_len, -1 (ooz refused it) or -2 (a block of another codec
// than Kraken: not tried). Both buffers need 64 bytes after their end (ooz reads and writes there). The window starts at
// dst. A 256 KiB block with the restart flag is decoded as if the output began at it (ooz 7.0 looks back to the
// output's start for its first-bytes rule; as tools/launcher/botmatch_text.cpp and the tester launcher's dcxkrak).
extern "C" int64_t hos_kraken_decode(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_len) {
    if (dst_len > 0x7fffff00u) return -1;
    if (!t_dec && !(t_dec = Kraken_Create())) return -1;
    KrakenDecoder *dec = t_dec;
    dec->src_used = dec->dst_used = 0;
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
        if (!Kraken_DecodeStep(dec, base, at, dst_len - got, src, src_len) || dec->src_used <= 0 ||
            (size_t)dec->src_used > src_len || dec->dst_used <= 0 || (size_t)dec->dst_used > dst_len - got)
            return -1;
        src += dec->src_used, src_len -= (size_t)dec->src_used, got += (size_t)dec->dst_used;
    }
    return src_len == 0 ? (int64_t)got : -1;
}
