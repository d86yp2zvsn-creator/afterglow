/* pad_bc7.cpp: the two BC7 block calls host/pad_art.c makes, as C: the vendored bc7decomp decodes
   (third_party/bc7decomp, richgel999, MIT or public domain), gpu/render/rx_bc7_block.h encodes. */
#include <stdint.h>

/* a single-source-file library: its .cpp is the implementation, compiled once, here */
#include "../third_party/bc7decomp/bc7decomp.cpp"
#include "../gpu/render/rx_bc7_block.h"

extern "C" int pad_bc7_decode_block(const unsigned char block[16], unsigned char rgba[64]) {
    return bc7decomp::unpack_bc7(block, (bc7decomp::color_rgba *)rgba) ? 0 : -1;
}

extern "C" void pad_bc7_encode_block(const unsigned char rgba[64], unsigned char block[16]) {
    rx::bc7_encode_block((const uint8_t(*)[4])rgba, block);
}
