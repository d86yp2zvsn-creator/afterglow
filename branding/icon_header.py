#!/usr/bin/env python3
"""Write host/afterglow_icon.h, the window icon's pixels, from branding/afterglow.ico's 64x64 entry. Run from the repo root."""
import struct

SIZE = 64
d = open("branding/afterglow.ico", "rb").read()
for i in range(struct.unpack_from("<H", d, 4)[0]):
    w, _, _, _, _, bpp, _, off = struct.unpack_from("<BBBBHHII", d, 6 + 16 * i)
    if w == SIZE and bpp == 32:
        break
else:
    raise SystemExit("no %dx%d 32-bit entry" % (SIZE, SIZE))
head = struct.unpack_from("<I", d, off)[0]
px = d[off + head:off + head + SIZE * SIZE * 4]
stride = SIZE * 4
rgba = bytearray()
for r in range(SIZE - 1, -1, -1):   # BMP rows run bottom-up
    row = px[r * stride:(r + 1) * stride]
    for j in range(0, stride, 4):
        b, g, red, a = row[j:j + 4]
        rgba += bytes((red, g, b, a))
with open("host/afterglow_icon.h", "w") as f:
    f.write("/* The window icon when no afterglow.png is beside the game: %dx%d RGBA, from branding/afterglow.ico by\n"
            "   branding/icon_header.py. */\n#pragma once\n" % (SIZE, SIZE))
    f.write("#define AG_ICON_W %d\nstatic const unsigned char kAgIcon[%d] = {\n" % (SIZE, len(rgba)))
    for k in range(0, len(rgba), 16):
        f.write("    " + ", ".join("0x%02x" % v for v in rgba[k:k + 16]) + ",\n")
    f.write("};\n")
