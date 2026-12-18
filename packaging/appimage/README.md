# Afterglow AppImage packaging (prototype)

`make_appimage.sh` assembles a self-contained `afterglow-<ver>-linux-x86_64.AppImage` on an
Ubuntu 24.04 (noble, glibc 2.39) host or CI runner. It is **not** run inside
Nix: the image must link against distro glibc and carry a distro toolchain, not
`/nix/store` paths. `AppRun` is the runtime entry point, `afterglow-launcher.desktop`
the desktop file. No file here is used by a normal source checkout or the Nix
package; behaviour is opt-in by building/running an AppImage. The default output
name takes `<ver>` from `tools/launcher/Cargo.toml`; override it with `--version`
or the path with `--out`.

## Runtime layout

```
AppRun                                  dispatch + environment (see below)
afterglow-launcher.desktop              AppImage root desktop file
afterglow-launcher.svg                  icon, from branding/afterglow-sigil.svg
usr/bin/afterglow-launcher              built by tools/launcher (release)
usr/bin/ag_launcher                     console entrypoint, same build
usr/bin/afterglow                       scripts/afterglow.sh with @share@/@lib@ -> $APPDIR
usr/bin/{clang,clang++,ld.lld,llvm-cxxfilt}   wrappers around usr/lib/llvm-18/bin
usr/bin/pkg-config                      host pkgconf binary
usr/bin/python3 -> ../lib/python-standalone/bin/python3
usr/lib/afterglow/afterglow_vk.so       prebuilt renderer (skips GPU sources in share)
usr/share/afterglow/                    scripts/, lifter/, host/, third_party/ (+ prebuilt
                                        liba64emit.so), branding/, gpu headers; same set
                                        as flake.nix installPhase
usr/lib/llvm-18/bin/                    real clang, clang++ (18.1.3), ld.lld, llvm-cxxfilt
usr/lib/llvm-18/lib/                    LLVM/clang shared libs + their private deps
usr/lib/llvm-18/lib/clang/18/include/   clang resource headers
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

`AppRun` sets `PATH`, `LD_LIBRARY_PATH`, `AFTERGLOW_BUNDLE_RUNTIME`,
`LIBRARY_PATH`, `PKG_CONFIG_PATH`, `HOS_GCC_DIR`, `AFTERGLOW_PACKAGED_REPO`,
`AFTERGLOW_PACKAGED_VK`, `AFTERGLOW_A64EMIT`, `AG_PYTHON`,
`PYTHONDONTWRITEBYTECODE=1`, and the four
`VULKAN_HEADERS_DIR`/`SPIRV_HEADERS_DIR`/`VMA_DIR`/`VULKAN_LOADER_DIR` paths
`scripts/build_vk.py` needs (so it never calls `nix-build`). With no argument
it execs `usr/bin/afterglow-launcher`; `lift|build|run` exec `usr/bin/afterglow`.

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
sudo apt-get install -y clang-18 lld-18 llvm-18 libclang-common-18-dev \
  libc6-dev libgcc-13-dev libstdc++-13-dev linux-libc-dev binutils \
  pkg-config libvulkan-dev spirv-headers \
  libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
  libopus-dev libssl-dev libsdl2-dev squashfs-tools unzip curl
# optional: libvulkan-dev, spirv-headers, vulkan-memory-allocator-dev (or let the
# script fall back to the repo's gpu/vk/compat/vma_direct/include/vk_mem_alloc.h)
packaging/appimage/make_appimage.sh --plan      # dry run: inputs, per-file bytes, misses
packaging/appimage/make_appimage.sh             # assemble + build the .AppImage
packaging/appimage/make_appimage.sh --no-image  # AppDir only
packaging/appimage/make_appimage.sh --skip-toolchain  # GUI-only AppDir (no lift/build)
```

Inputs default to `tools/launcher/target/release/afterglow-launcher` (+
`ag_launcher`), `work/afterglow_vk.so`, `third_party/a64-kit/lift/liba64emit.so`;
override with `--launcher/--ag-launcher/--vk/--a64emit`. `--root DIR` and
`--python-dir DIR` exist for offline/synthetic-root tests. The script never
touches `/nix/store` on a real host root.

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

Host-supplied on purpose (do **not** bundle, per design):

| host library | why |
|---|---|
| glibc (`ld-linux`, `libc.so.6`, `libm`, merged `libpthread`/`libdl`/`librt`, `libresolv`) | loader and libc must come from the host; image is linked against 2.39 as the floor |
| `libvulkan.so.1` + GPU drivers (Mesa/NVIDIA) | kernel/GPU driver ABI; `afterglow_vk.so` dlopens the loader |
| `libstdc++.so.6`, `libgcc_s.so.1` | Mesa/NVIDIA userspace drivers use the host C++ runtime; bundling a different one in the global library path breaks them. (clang's own private libstdc++/libgcc_s are bundled separately under `usr/lib/llvm-18/lib` and reached only by the tool wrappers.) |
| `libwayland-client` (+ `libwayland-*`), `libxkbcommon`, `libX11`, `libxcb` | desktop session and WSI integration, same libraries as the compositor/Mesa |
| `libfontconfig`, `libfreetype` | system font configuration |
| `libasound` | audio stack |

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
| Afterglow binaries + share tree (launcher, ag_launcher, afterglow_vk.so, liba64emit.so, 6.1 MB repo share) | ~50-100 MB (build-dependent; measured by `--plan`) |
| **AppDir total** | **~620-700 MB** |
| **afterglow-<ver>-linux-x86_64.AppImage** (squashfs zstd) | **~220-300 MB** (est. 2.5-3x compression; exact size printed at build) |

## Runtime linking (`scripts/build.py` / `scripts/build_vk.py`)

`AppRun` exports `AFTERGLOW_BUNDLE_RUNTIME="$APPDIR/usr/lib"`.

1. `scripts/build.py` links the Linux `duskbloods_game` with `-Wl,-rpath,$ORIGIN/lib`
   instead of the pkg-config `-L` paths, so no `/tmp/.mount_*` or sysroot path is
   baked into the binary, and adds `-static-libgcc` (no `libgcc_s.so.1` in
   `DT_NEEDED`; `libatomic` is already resolved through
   `find_static_libatomic`). After a successful link it copies
   `$AFTERGLOW_BUNDLE_RUNTIME/*.so*`, real files and SONAME symlinks, into
   `<WORK_DIR>/lib/` so `WORK_DIR/duskbloods_game` runs directly without `AppRun`.
2. `scripts/build_vk.py` leaves out the Vulkan-loader `-Wl,-rpath` when
   `AFTERGLOW_BUNDLE_RUNTIME` is set or when `VULKAN_LOADER_DIR/lib` contains no
   shared library. The loader `libvulkan.so.1` is dlopened from the host at run
   time. `build_vk.py` is not run from the packaged share tree (no `gpu/vk` C++
   sources there; the launcher's `install_packaged_vk` copies the prebuilt
   renderer).

When `AFTERGLOW_BUNDLE_RUNTIME` is unset (a source checkout or a Nix build),
`build.py` emits the usual pkg-config `-Wl,-rpath` flags and `build_vk.py` keeps
the loader rpath, so host and Nix behaviour stays unchanged.
