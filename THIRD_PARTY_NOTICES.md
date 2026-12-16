# Third Party Notices

This project is licensed under the GNU General Public License, version 3 or (at your option) any later version (GPL-3.0-or-later); the full text of version 3 is in `LICENSE`. It references and adapts components from the following third party projects.

## Hookshot
- Source: https://git.notrexed.dev/Hookshot/Hookshot (github.com/NotRexed/Hookshot is gone)
- Pinned Commit: `8b2e1d3b895a5f890dcb886d904b62d6b38df2c7` (tag: `v2.0.8-rc.1`)
- Upstream issue 915 (driver fault in a Linux pipeline compile): fixed by commit `2079b41fec8aa3b153299cc545cf13fc02cdaf8f`, an ancestor of `8b2e1d3` (`git merge-base --is-ancestor`).
- License: GNU General Public License v3.0 (GPL-3.0)
- Components referenced / adapted:
  - `a64-kit` ARM64 lifter and tools vendored in `third_party/a64-kit` and `lifter/`.
  - Horizon OS runtime foundation (`host/hos.h`, `host/hos_main.c`, `host/hos_mem.c`, `host/hos_thread.c`, `host/hos_svc.c`).
  - NVN2 and Vulkan rendering engine vendored in `gpu/` (`gpu/render/`, `gpu/vk/`).
- Notice: Reusing or linking code from Hookshot or a64-kit subjects derivative binaries to GPL-3.0 terms.

## LASRecomp
- Source: https://github.com/peiikai/LASRecomp (references/LASRecomp)
- Commit: `579fdad6d736c8fbf1d21943593731eb926b6659`
- License: MIT License
- Components referenced:
  - Finished port startup sequence patterns (`runtime/main.c`, `runtime/loader.c`).
  - HLE import dispatch structure and explicit stub whitelisting (`runtime/hle/`).
  - Fiber and delegate null safety patterns (`runtime/hle/delegate_null.c`).
- Notice: Used as a secondary MIT reference. NVN1 assumptions from LASRecomp are not applied to the Switch 2 NVN2 path.

## Lichii
- Source: https://github.com/zortos293/Lichii
- Pinned Commit: `d2eaae4f3abca636b030b726f107bace06f61079` (source archive https://github.com/zortos293/Lichii/archive/d2eaae4f3abca636b030b726f107bace06f61079.tar.gz, the one the reference Lichii build uses)
- License: GNU General Public License v3.0 (GPL-3.0-or-later)
- Components copied from `src/shader_recompiler/frontend/ampere/` into `gpu/vk/eden/shader_recompiler/frontend/ampere/`:
  - Unchanged (byte-identical to d2eaae4, checked with `diff`): `geometry_exit.h`, `instruction.h`, `program_address_map.h`, `program_capture.h`, `program_override.h`, `register_pressure.h`, `trap_guards.h`.
  - Modified: `lower_to_maxwell.h`. Hookshot additions are marked `(hookshot)`; additions made in this repository are marked `(afterglow)`: the `native_matrix_multiply` flag (HMMA.16816 lowers to one HMMA_nx2 word when the cooperative matrix self-test passed) and a `register_map_words` field that this lowering leaves at 0 (Hookshot's REGMAP_nx2 register renaming is not ported).
  - This includes the lowering of opcode 0x34e ("native program counter load", geometry stage only, d2eaae4 `lower_to_maxwell.h` line 3870) and opcodes 0x845 / 0x906 ("native immediate integer-to-float conversion", 0x906 rounding up, d2eaae4 `lower_to_maxwell.h` line 3220), along with SULD 0x998, SUST 0x99c, ISBERD 0x923 and ALD 0x321.

## Lichii-Dusk (plugin interface)
- Source: our Lichii fork (Lichii-Dusk contributors), commit `373fb4954e` ("core: optional native plugin interface (EDEN_NX2_PLUGIN)")
- License: GNU General Public License v3.0 or later (GPL-3.0-or-later)
- Component copied unchanged (byte-identical, checked with `cmp`): `src/core/plugin/lichii_plugin.h` -> `host/lichii_plugin.h`, the plugin ABI 1.0, so one plugin library loads in the emulator and here (`host/hos_plugin.c`).

## Suyu (Texture Decoders)
- Source: https://gitlab.com/suyu-emu/suyu
- License: GNU General Public License v2.0-or-later / v3.0-or-later
- Components referenced / adapted:
  - ASTC and BCN texture decompression and Tegra GOB swizzle routines vendored in `gpu/third_party/suyu/video_core/textures/` and `gpu/third_party/suyu/common/`.
  - The duplicate `gpu/third_party/suyu/shader_recompiler` was deleted in favour of the canonical Eden recompiler in `gpu/vk/eden/`.

## totk-pc-recomp
- Source: https://github.com/valentderah/totk-pc-recomp
- License: MIT License
- Components referenced:
  - Static recompilation architecture and pipeline design.

## SavageWindRecomp
- Source: https://github.com/Revivedx/SavageWindRecomp
- License: MIT License
- Components referenced:
  - Native Switch recompilation workflow.

## OpenSSL
- Source: https://github.com/openssl/openssl
- License: Apache License 2.0
- Components used: the host's `libssl`/`libcrypto` (found with `pkg-config openssl`, linked by `scripts/build.py`) as the TLS implementation behind the `nn::ssl` HLEs in `host/nn_ssl.c`.
- Notice: OpenSSL is linked, not vendored or modified. It is used only for the game's own client connections to loopback test servers, with this project's test CA; the system trust store is never loaded.

## ooz (Kraken decompressor)
- Source: https://github.com/powzix/ooz, the "Kraken decompressor for Windows" by Powzix (0503806)
- License: GNU General Public License v3.0 (GPL-3.0); compatible with this project's GPL-3.0-or-later
- Components vendored: `third_party/ooz/kraken.cpp`, `bitknit.cpp` and `lzna.cpp`, unmodified. `third_party/ooz/stdafx.h` is this project's own stand-in for the MSVC precompiled header they expect (Windows types, SSE2 include, the MSVC intrinsics and the timing calls its command-line half mentions).
- Use: decoding the game's KRAK-compressed `param/drawparam` gparams at startup when `HOS_GPARAM_FX` asks for an effect toggle, then re-wrapping the patched payload as a stored-block Kraken stream (`host/gparam_fx.c`). It also decodes the Controller Settings pad sprite's blocks on the first open when `HOS_PAD_ART=1` (`host/pad_art.c`). The decoder's own `main()` is compiled but unused (renamed at build time); `host/gparam_fx_ooz.cpp` and `host/pad_bc7.cpp` are the C++ in the host.
- Notice: Linking ooz subjects the resulting binary to GPL-3.0 terms, which this project already is.

## sse2neon
- Source: https://github.com/DLTcollab/sse2neon (`sse2neon.h` at the repository root)
- Pinned Commit: `2272251cc3ad9cba8b8c47c4065811cfb396b802`; md5 `d8acbea9e08d865270fe384fbf50530d` for `sse2neon.h`
- License: MIT License (`third_party/ooz/sse2neon-LICENSE`)
- Components vendored: `third_party/ooz/sse2neon.h`, unmodified.
- Use: the macOS build on Apple silicon (arm64), where ooz's SSE2 intrinsics are translated to NEON (`third_party/ooz/stdafx.h`).

## bc7decomp (BC7 block decoder)
- Source: https://github.com/richgel999/bc7enc_rdo (`bc7decomp.cpp` and `bc7decomp.h` at the repository root)
- Pinned Commit: `b9438627eef73a1157e84201b6fa6eb2ffd6d9f0`; md5 `ed9b8415299ba41068b55fe267d4b28f` for `bc7decomp.cpp`, `eedd142d7a79da3d3447955aa814bf44` for `bc7decomp.h`
- License: MIT or public domain, as the header of `bc7decomp.cpp` states
- Components vendored: `third_party/bc7decomp/bc7decomp.cpp` and `bc7decomp.h`, unmodified
- Use: `host/pad_bc7.cpp` includes them (a single-source-file library) to decode the Controller Settings pad sprite's 16-byte BC7 blocks when `HOS_PAD_ART=1`; the repainted blocks go back through the port's own encoder (`gpu/render/rx_bc7_block.h`, the block half of `rx_bc7.cpp`)
- Notice: the MIT/public-domain terms are compatible with this project's GPL-3.0-or-later.

## playDB-CNT
- Source: https://github.com/sikoGD/playDB-CNT
- License: Unlicensed / Proprietary (no license file present).
- Policy: Do not copy, vendor, or bundle playDB-CNT source or binaries. Run playDB-CNT unmodified as an external standalone process.

## EB Garamond
- Source: https://github.com/google/fonts/tree/main/ofl/ebgaramond (files `EBGaramond[wght].ttf` and `OFL.txt`); upstream https://github.com/octaviopardo/EBGaramond12 at commit `106a4a6d377987459ae5e68673a4570f13b957fb` (the commit google/fonts' `METADATA.pb` names for that file)
- Version: the variable font `EBGaramond[wght].ttf` instanced at `wght=400` and `wght=700` with fontTools 4.63.0, then subset to U+0020-007E, U+00A0-00FF, U+00D7, U+2013, U+2014, U+2018, U+2019, U+201C, U+201D, U+2026 (31,372 + 31,468 bytes)
- License: SIL Open Font License 1.1 (OFL-1.1); the full text ships with the bytes in `host/posix/menu_font_serif.h`
- Components referenced / adapted:
  - The menu's serif (title bar, tab strip, row names) in `gpu/vk/vk_menu.cpp`, drawn from the embedded bytes by `host/posix/gdi_posix.c`; nothing is installed and no font file ships beside the game.
- Notice: The font stays under the OFL-1.1, not the GPL; it is embedded as data, and its license text travels with it.
