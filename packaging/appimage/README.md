# Afterglow AppImage packaging (prototype)

`make_appimage.sh` assembles a self-contained `afterglow-<ver>-linux-x86_64.AppImage` on an
Ubuntu 24.04 (noble, glibc 2.39) host or CI runner. It is **not** run inside
Nix: the image must link against distro glibc and carry a distro toolchain, not
`/nix/store` paths. `AppRun` is the runtime entry point, `afterglow.desktop`
the desktop file. No file here is used by a normal source checkout or the Nix
package; behaviour is opt-in by building/running an AppImage. The default output
name takes `<ver>` from `tools/launcher/Cargo.toml`; override it with `--version`
or the path with `--out`.

## Runtime layout

```
AppRun                                  dispatch + environment (see below)
afterglow.desktop                       AppImage root desktop file
afterglow.svg                           icon, from branding/afterglow-sigil.svg
usr/bin/afterglow                       single Rust binary (window + lift/build/run)
usr/bin/{clang,clang++,ld.lld,llvm-cxxfilt}   wrappers around usr/lib/llvm-18/bin
usr/bin/pkg-config                      host pkgconf binary
usr/bin/python3 -> ../lib/python-standalone/bin/python3
usr/lib/afterglow/afterglow_vk.so       prebuilt renderer (skips GPU sources in share)
usr/share/licenses/afterglow/           LICENSE, THIRD_PARTY_NOTICES.md and generated SOURCE
usr/share/afterglow/                    scripts/, lifter/, host/, third_party/ (+ prebuilt
                                        liba64emit.so), branding/, gpu headers; same set
                                        as flake.nix installPhase
usr/lib/llvm-18/bin/                    real clang, clang++ (18.1.3), ld.lld, llvm-cxxfilt
usr/lib/llvm-18/lib/                    LLVM/clang shared libs + their private deps
usr/lib/llvm-18/lib/clang/18/include/   clang resource headers
usr/bin/llvm-profdata, usr/lib/llvm-18/lib/clang/18/lib/   for the launcher's tuning, when the build host has them
usr/lib/llvm-18/sysroot/                baseline glibc-2.39 sysroot:
  usr/include/                          glibc + kernel + libstdc++ + FFmpeg/Opus/OpenSSL/SDL2
  usr/lib/x86_64-linux-gnu/             crt*.o, libc.so/.a, libc.so.6, libm*, libgcc? no:
                                        glibc link inputs + static .a for bundled libs +
                                        symlinks for the shared libs in usr/lib
  usr/lib/gcc/x86_64-linux-gnu/13/      crtbegin*/crtend*, libgcc.a, libgcc_eh.a,
                                        libstdc++.a, libatomic.a
  usr/lib/x86_64-linux-gnu/pkgconfig/   FFmpeg/Opus/OpenSSL/SDL2 .pc, relocated to
                                        ${pcfiledir}/../../.. so no /usr paths remain
  usr/vulkan/include/vulkan, usr/spirv-headers/include/spirv/unified1,
  usr/vma/include/vk_mem_alloc.h, usr/vulkan-loader/lib (empty, for build_vk.py)
usr/lib/                                FFmpeg/Opus/OpenSSL/SDL2 shared libs + their
                                        non-host ldd closure
usr/lib/python-standalone/              pinned python-build-standalone 3.12 + lz4 wheel
usr/lib/gcc/lib/libatomic.a             HOS_GCC_DIR ($HOS_GCC_DIR/lib/libatomic.a)
```

`AppRun` sets `PATH`, `AFTERGLOW_BUNDLE_RUNTIME`,
`LIBRARY_PATH`, `PKG_CONFIG_PATH`, `HOS_GCC_DIR`, `AFTERGLOW_PACKAGED_REPO`,
`AFTERGLOW_PACKAGED_VK`, `AFTERGLOW_A64EMIT`, `AG_PYTHON`,
`PYTHONDONTWRITEBYTECODE=1`, and the four
`VULKAN_HEADERS_DIR`/`SPIRV_HEADERS_DIR`/`VMA_DIR`/`VULKAN_LOADER_DIR` paths
`scripts/build_vk.py` needs (so it never calls `nix-build`). `AppRun` leaves
`LD_LIBRARY_PATH` alone: host GPU drivers and child processes keep the host
search path, and the bundled binaries carry `DT_RUNPATH` instead (`patchelf
--set-rpath` at build time: `$ORIGIN/../lib` for `usr/bin` and
`usr/lib/llvm-18/bin` binaries, `$ORIGIN` for the `*.so*` in `usr/lib` and
`usr/lib/llvm-18/lib`, which also resolves their `DT_NEEDED` entries because
RUNPATH is per-object). `AppRun` always execs `usr/bin/afterglow`, which opens
the window with no arguments or runs `lift|build|run`.

The launcher side needs no env overrides: `layout.rs` now treats `/nix/store`,
`/usr`, `/opt`, `/bin`, `/sbin`, `/lib*`, `/tmp/.mount_*`, `$APPDIR`/`$APPIMAGE`
and read-only install dirs as packaged (works in `WORK_DIR` or
`~/.local/share/afterglow`), `find_repo_with` finds `<prefix>/share/afterglow`
from a `<prefix>/bin` launcher, and `install_packaged_vk` looks beside
`AFTERGLOW_PACKAGED_VK` or at `<prefix>/lib/afterglow/afterglow_vk.so`.
`third_party/a64-kit/lift/build_emit.py` honours `AFTERGLOW_A64EMIT` and accepts a
shipped `liba64emit.so` with no `.sha1` stamp or in a read-only folder.

## Build host requirements

Ubuntu 24.04 host/CI, building the inputs from the source checkout on that host
(so the binaries need glibc <= 2.39), then:

```sh
sudo apt-get update
sudo apt-get install -y clang-18 lld-18 llvm-18 libclang-common-18-dev libclang-rt-18-dev \
  libc6-dev libgcc-13-dev libstdc++-13-dev linux-libc-dev binutils \
  pkg-config libvulkan-dev spirv-headers \
  libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
  libopus-dev libssl-dev libsdl2-dev libzstd-dev squashfs-tools unzip curl patchelf file
# noble's libvulkan-dev is 1.3.275, too old for gpu/vk/vk_main.cpp:276-281
# (VK_PIPELINE_ROBUSTNESS_BUFFER_BEHAVIOR_*_2 needs VK_HEADER_VERSION >= 400).
# Install Vulkan-Headers >= 1.4 (here 1.4.363) before building afterglow_vk.so,
# e.g. copy their include/ over /usr/include; those headers also enter the sysroot.
# optional: libvulkan-dev, spirv-headers, vulkan-memory-allocator-dev (or let the
# script fall back to the repo's gpu/vk/compat/vma_direct/include/vk_mem_alloc.h)
packaging/appimage/make_appimage.sh --plan      # dry run: inputs, per-file bytes, misses
packaging/appimage/make_appimage.sh             # assemble + build the .AppImage
packaging/appimage/make_appimage.sh --no-image  # AppDir only
packaging/appimage/make_appimage.sh --skip-toolchain  # GUI-only AppDir (no lift/build)
```

Inputs default to `tools/launcher/target/release/afterglow`,
`work/afterglow_vk.so`, `third_party/a64-kit/lift/liba64emit.so`;
override with `--launcher/--vk/--a64emit`. `--root DIR` and
`--python-dir DIR` exist for offline/synthetic-root tests. `--src` must be a git
checkout: the `scripts`, `lifter`, `host`, `third_party` and `branding` share
trees are copied with `git ls-files` + `tar` (tracked files only), so a
gitignored `scripts/.env` and `__pycache__` stay out; a sparse file missing on
disk is reported. The generated `usr/share/licenses/afterglow/SOURCE` file uses
`AFTERGLOW_GIT_COMMIT` (else `HEAD`), `AFTERGLOW_SOURCE_URL` (else the git
remote, then `https://git.duskbluds.com/Afterglow/afterglow`) and
`AFTERGLOW_SOURCE_TAG` (else an exact tag on `HEAD`). The script never touches
`/nix/store` on a real host root.

## Pinned downloads (sha256 checked)

| file | size | sha256 |
|---|---|---|
| python-build-standalone `20261215` `cpython-3.12.16+20261215-x86_64-unknown-linux-gnu-install_only.tar.gz` | 59,846,364 B packed / 199,395,778 B unpacked | `bcf13b51a5db1de95ae4e72498c0d46f14dd79a7fee55b58cb7f4166687b9093` |
| lz4 `4.3.3` cp312 manylinux_2_17_x86_64 wheel | 1,265,014 B (unpacks into python site-packages) | `bca8fccc15e3add173da91be8f34121578dc777711ffd98d399be35487c934bf` |
| appimagetool `1.9.1` x86_64.AppImage (build-time only) | 15,092,216 B | `ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0` |

`--skip-download` fails if a pinned file is not already in `--cache`.
Reproducibility: pin the ubuntu:24.04 container digest and use an apt snapshot
for byte-identical apt inputs, pass a fixed `SOURCE_DATE_EPOCH` (default `0` in
the script), and reuse the pinned cache. appimagetool runs with
`--no-appstream --comp zstd` and `APPIMAGE_EXTRACT_AND_RUN=1` (no FUSE needed).

## Libraries: bundled vs host

Bundled in `usr/lib` (game and launcher `DT_NEEDED`/dlopen): FFmpeg
(libavcodec/libavutil/libswscale/libswresample), libopus, OpenSSL
(libssl/libcrypto), SDL2 (`libSDL2-2.0.so.0`; `-lSDL2` link symlink), plus their
non-host `ldd` closure. Static `.a` copies of those eight are in the sysroot for
an optional fully static link.

Host-supplied on purpose (`is_host_lib`, do **not** bundle):
- glibc (`ld-linux`, `libc.so.6`, `libm`, merged `libpthread`/`libdl`/`librt`,
  `libresolv`): loader and libc must come from the host; the image is linked
  against 2.39 as the floor.
- `libstdc++.so.6`, `libgcc_s.so.1`: Mesa/NVIDIA userspace drivers use the host
  C++ runtime; a different bundled copy breaks them. (clang's own private
  libstdc++/libgcc_s stay under `usr/lib/llvm-18/lib`, reached only by its own
  RUNPATH.)
- desktop/WSI shared with the compositor: `libwayland-*`, `libxkbcommon.so*`,
  `libX11*`, `libxcb*` (except `libxcb-xkb.so*`), `libXau*`, `libXdmcp*`.
  (`libxkbcommon-x11.so*` and its `libxcb-xkb.so*` dependency are bundled
  because minimal and Wayland-only systems often lack them.)
- GPU driver stack (Mesa/NVIDIA dlopen and NEEDED): `libvulkan.so.1`,
  `libdrm*`, `libgbm*`, `libEGL*`, `libGL*`, `libglapi*`, `libLLVM*`, `libelf*`,
  `libudev*`, `libxshmfence*`, `libexpat*`.
- generic runtime libs present on every desktop: `libzstd*`, `libz.so*`,
  `liblzma*`, `libbz2*`, `libffi*`, `libfontconfig*`, `libfreetype*`,
  `libasound*`. (`libzstd.so`/`libzstd.a` still go into the sysroot for
  `-lzstd` at lift time, but `libzstd.so.1` is not bundled under `usr/lib`.)

`is_host_lib` was checked against the noble `mesa-vulkan-drivers` 24.0.5 ICDs
(libvulkan_{intel,intel_hasvk,lvp,radeon,virtio}.so) and the bundle's runtime
depends closure (`libdisplay-info` did not appear in it on noble). Known residual:
`libxml2.so.2` stays bundled because
`librsvg-2.so.2` (a `libavcodec60` dependency) links it; a host Mesa ICD that
loads a same-soname `libxml2.so.2` would pick up the bundled copy (libxml2
soname differs per distro). The NVIDIA proprietary ICD could not be inspected
(no NVIDIA JSON on the analysis host).

`scripts/check_content.sh` is unaffected (no `.bin`, keys, game code or
generated `code_*.c` in packaging).

## Size estimate (uncompressed AppDir, then AppImage)

Measured from the Ubuntu noble package `Installed-Size` metadata and the pinned
downloads (the script's `--plan` prints the exact per-file total on the CI host):

| component | ~bytes |
|---|---|
| clang-18 + lld-18 + llvm-cxxfilt + libLLVM-18 + libclang-cpp18 + private deps + resource headers | ~205 MB |
| baseline sysroot: `/usr/include` copy (~50 MB) + glibc/crt/libgcc/libatomic/libstdc++.a (~15 MB) + static FFmpeg/Opus/OpenSSL/SDL2 `.a` (~25 MB) + Vulkan/SPIR-V/VMA headers (~10 MB) | ~100 MB |
| bundled runtime shared libs (FFmpeg/Opus/OpenSSL/SDL2 + non-host ldd closure) | ~60-80 MB |
| python-build-standalone 3.12 unpacked + lz4 | ~203 MB |
| Afterglow binaries + share tree (launcher, afterglow_vk.so, liba64emit.so, 6.1 MB repo share) | ~50-100 MB (build-dependent; measured by `--plan`) |
| **AppDir total** | **~620-700 MB** |
| **afterglow-<ver>-linux-x86_64.AppImage** (squashfs zstd) | **~220-300 MB** (est. 2.5-3x compression; exact size printed at build) |

## Runtime linking (`scripts/build.py` / `scripts/build_vk.py`)

`AppRun` exports `AFTERGLOW_BUNDLE_RUNTIME="$APPDIR/usr/lib"` and no
`LD_LIBRARY_PATH`. `make_appimage.sh` runs `patchelf --set-rpath` on the copied
binaries and libs (`set_runpath`/the final sweep): `$ORIGIN/../lib` for
`usr/bin/pkg-config` and
`usr/lib/llvm-18/bin/{clang,clang++,ld.lld,llvm-cxxfilt}`, `$ORIGIN` for
`usr/lib/*.so*` and `usr/lib/llvm-18/lib/*.so*`. The generated wrappers just
exec the binary; `afterglow_vk.so` (usr/lib/afterglow) needs no RUNPATH for its
host deps.

1. `scripts/build.py` links the Linux `afterglow` with `-Wl,-rpath,$ORIGIN/lib`
   instead of the pkg-config `-L` paths, so no `/tmp/.mount_*` or sysroot path is
   baked into the binary, and adds `-static-libgcc` (no `libgcc_s.so.1` in
   `DT_NEEDED`; `libatomic` is already resolved through
   `find_static_libatomic`). After a successful link it copies
   `$AFTERGLOW_BUNDLE_RUNTIME/*.so*`, real files and SONAME symlinks, into
   `<WORK_DIR>/lib/` so `WORK_DIR/afterglow` runs directly without `AppRun`.
2. `scripts/build_vk.py` leaves out the Vulkan-loader `-Wl,-rpath` when
   `AFTERGLOW_BUNDLE_RUNTIME` is set or when `VULKAN_LOADER_DIR/lib` contains no
   shared library. The loader `libvulkan.so.1` is dlopened from the host at run
   time. `build_vk.py` is not run from the packaged share tree (no `gpu/vk` C++
   sources there; the launcher's `install_packaged_vk` copies the prebuilt
   renderer).

When `AFTERGLOW_BUNDLE_RUNTIME` is unset (a source checkout or a Nix build),
`build.py` emits the usual pkg-config `-Wl,-rpath` flags and `build_vk.py` keeps
the loader rpath, so host and Nix behaviour stays unchanged.
