// The Kraken decoder for shader_archive.cpp: third_party/ooz (powzix, GPLv3), unmodified, in an unnamed namespace so that nothing of
// it meets the host's own copy when both are linked into one binary (AFTERGLOW_GAME_LIB)
#include "../../third_party/ooz/stdafx.h"
#define main ooz_main
namespace {
#include "../../third_party/ooz/kraken.cpp"
#include "../../third_party/ooz/lzna.cpp"
#include "../../third_party/ooz/bitknit.cpp"
}
#undef main

#include <cstring>

#include "shader_archive.h"

namespace agvk {

// (as host/gparam_fx_ooz.cpp hos_kraken_decode: a 256 KiB block with the restart flag begins a window of its own, which
// Kraken_Decompress does not know: it refuses the second block of every archive written that way)
bool kraken_decode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t out_n) {
    constexpr size_t kPad = 64;   // (the decoder reads and writes that far past the end of its buffers)
    if (out_n > 0x7fffff00u || n > SIZE_MAX - kPad) return false;
    std::vector<uint8_t> src(n + kPad);
    std::memcpy(src.data(), in, n);
    out.assign(out_n + kPad, 0);
    KrakenDecoder* dec = Kraken_Create();
    if (!dec) return false;
    const uint8_t* at = src.data();
    size_t left = n, got = 0;
    bool ok = true;
    while (got < out_n) {
        uint8_t* base = out.data();
        int offset = (int)got;
        if ((got & 0x3FFFF) == 0) {
            if (left < 2 || (at[0] & 0x0F) != 0x0C || (!(at[0] >> 6 & 1) && (at[1] & 0x7F) != 6)) { ok = false; break; }
            if (at[0] & 0x80) base += got, offset = 0;
        }
        dec->src_used = dec->dst_used = 0;
        if (!Kraken_DecodeStep(dec, base, offset, out_n - got, at, left) || dec->src_used <= 0 || (size_t)dec->src_used > left ||
            dec->dst_used <= 0 || (size_t)dec->dst_used > out_n - got) { ok = false; break; }
        at += dec->src_used, left -= (size_t)dec->src_used, got += (size_t)dec->dst_used;
    }
    Kraken_Destroy(dec);
    out.resize(out_n);
    return ok && left == 0;
}

} // namespace agvk
