# Third Party Notices

This project is licensed under the GNU General Public License, version 3 or (at your option) any later version (GPL-3.0-or-later); the full text of version 3 is in `LICENSE`. Release downloads ship a generated `SOURCE` file beside `LICENSE` (at the Windows bundle root and in `usr/share/licenses/afterglow/` in the AppImage) that names the full commit and release tag of the build and links to the repository's `.tar.gz` and `.zip` archives for that commit. It references and adapts components from the following third party projects.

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
- Use: decoding the game's KRAK-compressed `param/drawparam` gparams at startup when `HOS_GPARAM_FX` asks for an effect toggle, then re-wrapping the patched payload as a stored-block Kraken stream (`host/gparam_fx.c`). It also decodes the Controller Settings pad sprite's blocks on the first open when `HOS_PAD_ART=1` (`host/pad_art.c`), and the game's DCX KRAK files in place of its lifted Oodle decoder (`HOS_NATIVE_DECOMP`, `host/hos_decomp.c`). The renderer has a copy of its own (`gpu/vk/shader_archive_kraken.cpp` includes the unmodified sources) for the player's shader archives in `--prepare-shaders`. The decoder's own `main()` is compiled but unused (renamed at build time); `host/gparam_fx_ooz.cpp` and `host/pad_bc7.cpp` are the C++ in the host. The launcher's Cargo build links the same decoder through `tools/launcher/build.rs` (the `cc` crate compiles `third_party/ooz/kraken.cpp`, `bitknit.cpp` and `lzna.cpp`, unmodified, into `afterglow`).
- Notice: Linking ooz subjects the resulting binary to GPL-3.0 terms, which this project already is.

## sse2neon
- Source: https://github.com/DLTcollab/sse2neon (`sse2neon.h` at the repository root)
- Pinned Commit: `2272251cc3ad9cba8b8c47c4065811cfb396b802`; md5 `d8acbea9e08d865270fe384fbf50530d` for `sse2neon.h`
- License: MIT License (`third_party/ooz/sse2neon-LICENSE`)
- Components vendored: `third_party/ooz/sse2neon.h`, unmodified.
- Use: the macOS build on Apple silicon (arm64), where ooz's SSE2 intrinsics are translated to NEON (`third_party/ooz/stdafx.h`).

## zlib
- Source: https://github.com/madler/zlib; the Rust launcher links `libz-sys` 1.1.33 (`MIT OR Apache-2.0`, verified from its crate manifest) with the `static` feature (Cargo.lock checksum `fee3f59f4321dab0c78d828942e7aa09d0bd8ad6e78a501977e6bf3d02938045`), which builds zlib from its bundled C sources.
- License: zlib License
- Components used: zlib's `adler32.c`, `compress.c`, `crc32.c`, `deflate.c`, `inffast.c`, `inflate.c`, `inftrees.c`, `trees.c`, `uncompr.c`, `zutil.c`, compiled unmodified and linked statically into the launcher (`tools/launcher/build.rs` via `libz-sys`).
- Use: inflating the game's DFLT DCX files and writing the Bot Match text mod as a zlib level 9 DCX (`tools/launcher/botmatch_text.cpp:94,105`); deflating the files in "afterglow-logs.zip" (`tools/launcher/src/collect.rs`).
- Rust build: `tools/launcher/build.rs` compiles `botmatch_text.cpp` against that static zlib and names the archive (`cargo:rustc-link-lib=static=z`); `flate2` (1.1.11 in `tools/launcher/Cargo.lock`) stays on the pure-Rust `miniz_oxide` backend because its `zlib` feature is not enabled, so exactly one zlib is linked. `libz-sys`'s `vcpkg` 0.2.15 build dependency (`MIT/Apache-2.0`, verified from its crate manifest) only runs when a system zlib is requested, which this build does not do. All 715 Cargo registry crates were verified from local crate manifests: 0 missing licenses, 0 GPL-3.0 conflicts.
- Notice: the zlib licence is permissive and compatible with this project's GPL-3.0-or-later.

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

## gpui (GPUI)
- Source: https://github.com/zed-industries/gpui (crates.io `gpui` 0.3.0, `crates/gpui`)
- Pinned Commit: `531fd5df2f7fb9c6f8406f885c5254dfa5755ba9`; Cargo.lock checksum `92c8921628e3982138048a3f759d156040a440ca299c99977a8472e4c311035c`
- License: Apache License 2.0 (Apache-2.0); copyright 2022-2025 Zed Industries, Inc.
- Components used: the GPUI UI framework as a Cargo dependency of `tools/launcher` (`afterglow`), not vendored or modified.
- Notice: Apache-2.0 is compatible with GPL-3.0; the combined launcher binary is distributed under GPL-3.0-or-later.

## gpui-component (GPUI Kit components)
- Source: https://github.com/longbridge/gpui-kit (crates.io `gpui-component` 1.0.0, `crates/component`)
- Pinned Commit: `9c586e3a6ee147841a75aed97a33dcc8f47a870f`; Cargo.lock checksum `9f7120d6584a1008974c4cd47085dc7e3a418db22dc499fa2fac062961300339`
- License: Apache License 2.0 (Apache-2.0); copyright 2024-2026 Longbridge <https://longbridge.com>
- Components used: the GPUI Kit widget library as a Cargo dependency of `tools/launcher` (`afterglow`), not vendored or modified.
- Notice: Apache-2.0 is compatible with GPL-3.0; the combined launcher binary is distributed under GPL-3.0-or-later.

## gpui_platform (GPUI platform selector)
- Source: https://github.com/zed-industries/gpui (crates.io `gpui_platform` 0.3.0, `crates/gpui_platform`)
- Pinned Commit: `531fd5df2f7fb9c6f8406f885c5254dfa5755ba9`; Cargo.lock checksum `7efcdfacb024cdf0e542353fb81900d74208ccf616cae844d9e7442a106d42d1`
- License: Apache License 2.0 (Apache-2.0); copyright 2022-2025 Zed Industries, Inc.
- Components used: selecting the GPUI platform backend as a Cargo dependency of `tools/launcher` (`afterglow`), not vendored or modified.
- Notice: Apache-2.0 is compatible with GPL-3.0; the combined launcher binary is distributed under GPL-3.0-or-later.

## Update client crates (launcher self-update)
These crates are resolved in `tools/launcher/Cargo.lock` and consumed unmodified from crates.io; nothing is vendored into the tree.

### ureq
- Source: https://github.com/algesten/ureq (crates.io `ureq` 3.6.0)
- License: MIT OR Apache-2.0
- Components used: HTTPS client for the release feed and asset download (`default-features = false`, features `json`, `rustls-no-provider`, `rustls-webpki-roots`).
- Notice: MIT and Apache-2.0 are compatible with GPL-3.0. Its dependency `ureq-proto` 0.7.2 and `untrusted` 0.9.0 are the same permissive families (MIT OR Apache-2.0, ISC).

### rustls
- Source: https://github.com/rustls/rustls (crates.io `rustls` 0.23.49, `rustls-pki-types` 1.16.0, `rustls-webpki` 0.103.17)
- License: rustls Apache-2.0 OR ISC OR MIT; rustls-pki-types MIT OR Apache-2.0; rustls-webpki ISC
- Components used: TLS 1.2/1.3 client with the `ring` provider (`ring` feature, `std`, `tls12`), not `aws-lc-rs`.
- Notice: all three families are permissive and compatible with GPL-3.0.

### webpki-roots
- Source: https://github.com/rustls/webpki-roots (crates.io `webpki-roots` 1.0.12)
- License: CDLA-Permissive-2.0 (data-only root certificate list)
- Components used: TLS root certificates for the update client.
- Notice: permissive data license, compatible with GPL-3.0.

### ring
- Source: https://github.com/briansmith/ring (crates.io `ring` 0.17.14)
- License: ISC-style for new code (`LICENSE`); BoringSSL/OpenSSL-derived code under ISC and Apache-2.0 (`LICENSE-BoringSSL`); Brian Gladman's assembly and other bits under their permissive terms (`LICENSE-other-bits`); bundled `once_cell` polyfill under MIT OR Apache-2.0.
- Components used: cryptography backend for rustls (`ring` provider) and `ring::signature::ED25519` to verify the Ed25519 signature over `afterglow-manifest.json` before the launcher trusts its sha256; built from the crate's shipped pregenerated assembly, not modified.
- Notice: the BoringSSL/OpenSSL-derived portions are ISC/Apache-2.0, both GPL-3.0-compatible; no `NOTICE` file is shipped with the crate.

### base64
- Source: https://github.com/marshallpierce/rust-base64 (crates.io `base64` 0.23.1)
- License: MIT OR Apache-2.0
- Components used: decoding the base64 `afterglow-manifest.json.sig` attachment (`default-features = false`, feature `std`); not modified.
- Notice: MIT and Apache-2.0 are compatible with GPL-3.0.


## Cargo dependencies (Rust launcher)
- Source: crates.io, resolved in `tools/launcher/Cargo.lock`; nothing is vendored into the tree.
- Scope: 729 registry crates, each crate's SPDX expression read from its own `Cargo.toml` in the local registry/vendor cache; 0 crates without a license, 0 under a GPL-3.0-incompatible license.
- License families: MIT, Apache-2.0, BSD-2-Clause, BSD-3-Clause, ISC and 0BSD make up the bulk; the non-MIT/Apache families are `Unicode-3.0` (the `icu_*` crates), `Zlib` (`zlib-rs`, `miniz_oxide`, `foldhash`, `slotmap`, `bytemuck` and others), `MPL-2.0` (`cbindgen`, `dwrote`, `option-ext`), `BSL-1.0` (`ryu`, `xxhash-rust`), `CC0-1.0` (`dunce`, `imgref`, `notify`, `tiny-keccak`), `CDLA-Permissive-2.0` (`webpki-roots`, permissive data-only license) and one `(MIT OR Apache-2.0) AND NCSA` case (`libfuzzer-sys`, build/dev only; NCSA is permissive and GPL-compatible).
- Notice: MPL-2.0 files are consumed unmodified and their sources remain available from crates.io; every family above is compatible with this project's GPL-3.0-or-later.

## llvm-mingw (20261117) and compiler runtime libraries
- Source: https://github.com/mstorsjo/llvm-mingw/releases/tag/20261117 (bundle: `converter/bin`, `converter/lib/clang/23`, `converter/x86_64-w64-mingw32`, `converter/llvm-mingw/LICENSE.TXT`)
- Components: LLVM/Clang 23.1.6, lld, compiler-rt builtins, libc++, libc++abi, libunwind (Apache License 2.0 WITH LLVM-exception); mingw-w64 headers/runtime and winpthreads (Zope Public License 2.1 / permissive per-file header licenses; winpthreads MIT); GNU libstdc++/libgcc are not shipped.
- Notice: unmodified binaries and headers from the llvm-mingw 20261117 UCRT x86_64 release are staged into the converter bundle to compile and link the lifted game on the user's machine. This project's converter bundle does not modify them.

## SDL2 / SDL3
- SDL2 2.32.8: https://github.com/libsdl-org/SDL/releases/tag/release-2.32.8 (MSYS2 UCRT64 build mingw-w64-ucrt-x86_64-SDL2-2.32.8-1) — zlib License; DLL and headers in `converter/sysroot`.
- SDL3 (optional): https://github.com/libsdl-org/SDL/releases/tag/release-3.4.14 — zlib License; copied beside the game as `SDL3.dll` only if present when the bundle is assembled; the game dlopens it for newer input support.

## FFmpeg
- Source: https://github.com/BtbN/FFmpeg-Builds/releases (`ffmpeg-master-latest-win64-lgpl-shared.zip`, snapshot N-129349-g67240ca40f-20261128; upstream git commit `67240ca40f` of https://git.ffmpeg.org/ffmpeg.git)
- License: GNU Lesser General Public License v3.0 (`converter/sysroot/LICENSE.txt`); shipped shared libraries avcodec-63, avutil-61, swscale-10, swresample-7; headers and import libraries for avcodec/avutil/swscale/swresample (+ avdevice-63/avfilter-12/avformat-63 staged from the same build) in `converter/sysroot`.
- Notice: unmodified shared build binaries; the corresponding source is available at the upstream URL/commit (or the BtbN build artifacts), dynamically linked by the game.

## opus
- Source: https://github.com/xiph/opus/releases/tag/v1.6.1 (MSYS2 UCRT64 mingw-w64-ucrt-x86_64-opus-1.6.1)
- License: BSD 3-Clause (`share/licenses/opus/COPYING` upstream)
- Component: `libopus-0.dll` and headers/import libs in `converter/sysroot`; unmodified.

## CPython (Windows converter bundle)
- Source: https://www.python.org/ftp/python/3.12.10/python-3.12.10-embed-amd64.zip (CPython 3.12.10, Windows embeddable package, x86-64)
- SHA-256: `4acbed6dd1c744b0376e3b1cf57ce906f9dc9e95e68824584c8099a63025a3c3`
- License: Python Software Foundation License Version 2 (PSF-2.0, GPL-compatible)
- Component: unmodified embeddable runtime staged into `toolchain/python/`; the launcher runs the lifter with its `toolchain/python/python.exe`.

## lz4
- Source: https://github.com/lz4/lz4/releases/tag/v1.11.1
- License: BSD 2-Clause
- Component: `lz4.dll` built from `lz4/lib/lz4.c` during bundle creation (`converter/bin/lz4.dll`), used by the lifter's lz4.block.
- Wheel: lz4 4.3.3 (`lz4-4.3.3-cp312-cp312-win_amd64.whl`) from https://files.pythonhosted.org/packages/c4/5d/7b70965a0692de29af2af1007fe837f46fd456bbe2aa8f838a8543a3b5cb/lz4-4.3.3-cp312-cp312-win_amd64.whl
- Wheel SHA-256: `5d35533bf2cee56f38ced91f766cd0038b6abf46f438a80d50c52750088be93f`
- Wheel component: unpacked into `toolchain/python/Lib/site-packages/` (lz4 and lz4.block) for the embedded Python runtime.

## OpenSSL (Windows converter bundle)
- The Windows llvm-mingw bundle stages OpenSSL 4.1.0 (https://github.com/openssl/openssl/releases/tag/openssl-4.1.0, MSYS2 UCRT64 mingw-w64-ucrt-x86_64-openssl-4.1.0-1, Apache License 2.0): `libcrypto-4-x64.dll`, `libssl-4-x64.dll`, headers/import libs, `etc/ssl`, `share/licenses/openssl/LICENSE`.

## zstd (Zstandard)
- Source: https://github.com/facebook/zstd/releases/tag/v1.5.7 (pinned archive `v1.5.7.tar.gz`, SHA-256 `37d7284556b20954e56e1ca85b80226768902e2edabd3b649e9e72c0c9012ee3`)
- License: dual-licensed under BSD 3-Clause and GPLv2; this project elects the BSD 3-Clause license (`converter/sysroot/licenses/zstd-LICENSE.txt` in Windows bundles), which is compatible with GPL-3.0-or-later.
- Components used: on Windows (llvm-mingw and MSVC), `lib/common`, `lib/compress` and `lib/decompress` are compiled unmodified into static `libzstd.a` / `zstd.lib` (`converter/sysroot/lib/libzstd.a`) and linked into the host runtime and launcher; on Linux and macOS, the system `libzstd` library is linked via `pkg-config`.
- Use: decompressing and recompressing the BCAT regulation file in `host/dusk_fullmap.c` (`HOS_HAVE_ZSTD`) for the Bot Match / full-map mission entries.
