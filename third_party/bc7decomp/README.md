# bc7decomp

BC7 (BPTC) block decoder from richgel999's `bc7enc_rdo`, unmodified: `bc7decomp.cpp` and `bc7decomp.h`.

- Source: https://github.com/richgel999/bc7enc_rdo (files at the repository root)
- Pinned commit: `b9438627eef73a1157e84201b6fa6eb2ffd6d9f0`; md5 `ed9b8415299ba41068b55fe267d4b28f`
  for `bc7decomp.cpp` and `eedd142d7a79da3d3447955aa814bf44` for `bc7decomp.h`
- License: MIT or public domain, as stated in the header of `bc7decomp.cpp`
- Use: `host/pad_bc7.cpp` includes the .cpp (it is a single-source-file library), so `scripts/build.py`
  compiles the host unchanged. `host/pad_art.c` decodes the pad sprite's blocks with it when
  `HOS_PAD_ART=1` -- the same decoder IN33/repaint.py measured the four face letters with.
