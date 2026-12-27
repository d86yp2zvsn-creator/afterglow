#!/usr/bin/env bash
# Afterglow AppImage assembler (prototype).
#
# Runs on an Ubuntu 24.04 (noble, glibc 2.39) host or CI runner, NOT inside Nix:
# the AppImage must be linked against the baseline distro glibc and must carry a
# baseline toolchain, not /nix/store paths. The host only supplies the copied
# files and its packaging tools (git, tar, unzip, patchelf, coreutils,
# binutils' readelf).
#
# Layout built in $WORK/Afterglow.AppDir:
#   AppRun                        runtime entry (see packaging/appimage/AppRun)
#   afterglow.desktop              AppImage desktop entry (root of the AppDir)
#   afterglow.svg                  hicolor icon, from branding/afterglow-sigil.svg
#   usr/bin/afterglow              the single Rust binary (window + lift/build/run)
#   usr/bin/{clang,clang++,ld.lld,llvm-cxxfilt,pkg-config}{,3} wrappers/symlinks
#   usr/lib/afterglow/afterglow_vk.so
#   usr/share/afterglow/          scripts, lifter, host, third_party (+ prebuilt
#                                 liba64emit.so), branding, gpu headers (like flake.nix)
#   usr/share/licenses/afterglow/ LICENSE, THIRD_PARTY_NOTICES.md and SOURCE
#   usr/lib/llvm-18/bin/          real clang, clang++, ld.lld, llvm-cxxfilt
#   usr/lib/llvm-18/lib/          LLVM/clang libraries and their private deps
#   usr/lib/llvm-18/lib/clang/18/include/   clang resource headers
#   (when the host has them, for the launcher's tuning: usr/bin/llvm-profdata and clang's profile runtime)
#   usr/lib/llvm-18/sysroot/      baseline glibc link inputs, /usr/include (glibc,
#                                 kernel, libstdc++, FFmpeg/Opus/OpenSSL/SDL2/zstd),
#                                 crt*.o, libgcc/libstdc++/libatomic.a
#                                 (static), relocated .pc files, Vulkan/SPIR-V/VMA
#                                 headers, symlinks for shared libs
#   usr/lib/                      bundled FFmpeg/Opus/OpenSSL/SDL2 shared libs and
#                                 their non-host runtime deps
#   usr/lib/python-standalone/    pinned python-build-standalone 3.12 + lz4 4.3.3
#   usr/lib/gcc/lib/libatomic.a   HOS_GCC_DIR for scripts/build.py
#
# Pinned downloads (sha256 checked; put them in $CACHE to stay offline):
#   python-build-standalone 20261215 cpython-3.12.16 install_only
#   lz4 4.3.3 cp312 manylinux x86_64 wheel (unpacked into its site-packages)
#   appimagetool 1.9.1 x86_64.AppImage (only used to build the outer .AppImage)
#
# Ubuntu packages the runner needs (CI installs them first):
#   apt-get install -y clang-18 lld-18 llvm-18 libclang-common-18-dev \
#     libclang-rt-18-dev libc6-dev libgcc-13-dev libstdc++-13-dev linux-libc-dev binutils \
#     pkg-config libvulkan-dev spirv-headers \
#     libavcodec-dev libavutil-dev libswscale-dev libswresample-dev \
#     libopus-dev libssl-dev libsdl2-dev libzstd-dev squashfs-tools unzip curl patchelf
#
# Usage: packaging/appimage/make_appimage.sh [options]
set -euo pipefail

note() { echo "make_appimage: $*" >&2; }
die() { echo "make_appimage: $*" >&2; exit 1; }

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
REPO=$(CDPATH= cd -- "$SCRIPT_DIR/../.." && pwd)
WORK="$REPO/.appimage-build"
OUT=""
VERSION=""
LAUNCHER=""
VK_SO=""
A64EMIT=""
HOST_ROOT="${ROOT:-/}"
PYTHON_DIR=""
CACHE=""
PLAN=0
NO_IMAGE=0
SKIP_TOOLCHAIN=0
SKIP_DOWNLOAD=0
APPIMAGETOOL="${APPIMAGETOOL:-}"
VMA_INCLUDE="${VMA_INCLUDE:-}"

PINNED_PYTHON_URL="https://github.com/astral-sh/python-build-standalone/releases/download/20261215/cpython-3.12.16%2B20261215-x86_64-unknown-linux-gnu-install_only.tar.gz"
PINNED_PYTHON_SHA256="bcf13b51a5db1de95ae4e72498c0d46f14dd79a7fee55b58cb7f4166687b9093"
PINNED_LZ4_URL="https://files.pythonhosted.org/packages/d9/93/4a7e489156fa7ded03ba9cde4a8ca7f373672b5787cac9a0391befa752a1/lz4-4.3.3-cp312-cp312-manylinux_2_17_x86_64.manylinux2014_x86_64.whl"
PINNED_LZ4_SHA256="bca8fccc15e3add173da91be8f34121578dc777711ffd98d399be35487c934bf"
PINNED_APPIMAGETOOL_URL="https://github.com/AppImage/appimagetool/releases/download/1.9.1/appimagetool-x86_64.AppImage"
PINNED_APPIMAGETOOL_SHA256="ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0"

usage() {
    cat <<'EOF'
usage: make_appimage.sh [options]
  --src DIR             checkout with the built artifacts (default: repo root)
  --work DIR            build area (default: $src/.appimage-build)
  --out FILE            output AppImage (default: $work/afterglow-<ver>-linux-x86_64.AppImage)
  --version VER         version in the default output name (default: tools/launcher/Cargo.toml)
  --launcher FILE       afterglow launcher binary (default: $src/tools/launcher/target/release/afterglow)
  --vk FILE             afterglow_vk.so (default: $src/work/afterglow_vk.so)
  --a64emit FILE        liba64emit.so (default: $src/third_party/a64-kit/lift/liba64emit.so)
  --root DIR            filesystem root the host files are read from (default: /)
  --python-dir DIR      portable python prefix to copy (default: download pinned)
  --cache DIR           download cache (default: $work/cache)
  --vma-include FILE    vk_mem_alloc.h path (default: host /usr/include, then repo compat)
  --appimagetool FILE   appimagetool binary (default: pinned 1.9.1 download)
  --skip-download       fail instead of downloading python/lz4/appimagetool
  --skip-toolchain      GUI-only AppDir (no clang/python; lift/build unavailable)
  --no-image            assemble AppDir only (do not run appimagetool)
  --plan                check inputs and print files+sizes; write nothing
  -h, --help            this text
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --src) REPO=$2; shift 2 ;;
        --work) WORK=$2; shift 2 ;;
        --out) OUT=$2; shift 2 ;;
        --version) VERSION=$2; shift 2 ;;
        --launcher) LAUNCHER=$2; shift 2 ;;
        --vk) VK_SO=$2; shift 2 ;;
        --a64emit) A64EMIT=$2; shift 2 ;;
        --root) HOST_ROOT=$2; shift 2 ;;
        --python-dir) PYTHON_DIR=$2; shift 2 ;;
        --cache) CACHE=$2; shift 2 ;;
        --vma-include) VMA_INCLUDE=$2; shift 2 ;;
        --appimagetool) APPIMAGETOOL=$2; shift 2 ;;
        --skip-download) SKIP_DOWNLOAD=1; shift ;;
        --skip-toolchain) SKIP_TOOLCHAIN=1; shift ;;
        --no-image) NO_IMAGE=1; shift ;;
        --plan) PLAN=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *) echo "make_appimage: unknown option $1" >&2; usage >&2; exit 2 ;;
    esac
done

REPO=$(CDPATH= cd -- "$REPO" && pwd)
git -C "$REPO" rev-parse --show-toplevel >/dev/null 2>&1 || die "--src must be a git checkout: $REPO"
LAUNCHER=${LAUNCHER:-$REPO/tools/launcher/target/release/afterglow}
VK_SO=${VK_SO:-$REPO/work/afterglow_vk.so}
A64EMIT=${A64EMIT:-$REPO/third_party/a64-kit/lift/liba64emit.so}
CACHE=${CACHE:-$WORK/cache}
APPDIR="$WORK/Afterglow.AppDir"
if [ -z "$VERSION" ]; then
    VERSION=$(sed -n 's/^version = "\([^"]*\)"/\1/p' "$REPO/tools/launcher/Cargo.toml" 2>/dev/null | head -n1 || true)
fi
VERSION=${VERSION:-0.0.0}
OUT=${OUT:-$WORK/afterglow-$VERSION-linux-x86_64.AppImage}
HOST_ROOT=${HOST_ROOT%/}   # "" for "/"
SYSREL="usr/lib/llvm-18/sysroot"
SYS="$APPDIR/$SYSREL"
MISSING=()
declare -A TAKEN=()
TOTAL=0
COUNT=0

rp() { printf '%s%s' "$HOST_ROOT" "$1"; }   # host path for an absolute path
# release content excludes: shared list, one shell glob per line (repo-relative paths)
EXCLUDE_FILE="$REPO/packaging/release_exclude.txt"
[ -f "$EXCLUDE_FILE" ] || die "missing release exclude list: $EXCLUDE_FILE"
EXCLUDES=()
while IFS= read -r line || [ -n "$line" ]; do
    line="${line#"${line%%[![:space:]]*}"}"
    line="${line%"${line##*[![:space:]]}"}"
    case "$line" in ''|'#'*) continue ;; esac
    EXCLUDES+=("$line")
done < "$EXCLUDE_FILE"
is_excluded() {
    local path=$1 pat
    for pat in "${EXCLUDES[@]}"; do
        # shellcheck disable=SC2053
        if [[ "$path" == $pat ]]; then return 0; fi
    done
    return 1
}
if [ "$PLAN" = 0 ]; then
    command -v patchelf >/dev/null 2>&1 || die "patchelf not found on PATH (apt-get install patchelf)"
fi
# RUNPATH for a bundled ELF so no global LD_LIBRARY_PATH is needed
set_runpath() { # set_runpath <appdir-rel> <rpath>
    local f="$APPDIR/$1"
    [ "$PLAN" = 0 ] || return 0
    [ -f "$f" ] && [ ! -L "$f" ] || return 0
    case "$(readelf -l "$f" 2>/dev/null || true)" in
        *DYNAMIC*) patchelf --set-rpath "$2" "$f" ;;
    esac
}
record() { # record <bytes> <what>
    TOTAL=$((TOTAL + $1))
    COUNT=$((COUNT + 1))
    if [ "$PLAN" = 1 ]; then
        printf '  %10s  %s\n' "$1" "$2"
    fi
}
size_of() { du -sb -- "$1" 2>/dev/null | cut -f1; }
missing() { MISSING+=("$*"); }
take_file() { # take_file <appdir-rel> <src>
    local dest="$1" src="$2" real
    if [ ! -e "$src" ]; then missing "$dest <- $src"; return 0; fi
    if [ -n "${TAKEN[$dest]+x}" ]; then return 0; fi
    TAKEN[$dest]=1
    real=$(readlink -f -- "$src")
    record "$(size_of "$real")" "$dest"
    if [ "$PLAN" = 0 ]; then
        mkdir -p "$APPDIR/$(dirname -- "$dest")"
        # resolve the source but keep the destination name: clang and the wrappers read argv[0]
        cp -a -- "$real" "$APPDIR/$dest"
    fi
}
take_dir() {
    local dest="$1" src="$2"
    if [ ! -d "$src" ]; then missing "$dest <- $src/"; return 0; fi
    if [ -n "${TAKEN[$dest]+x}" ]; then return 0; fi
    TAKEN[$dest]=1
    record "$(size_of "$src")" "$dest/"
    if [ "$PLAN" = 0 ]; then
        mkdir -p "$APPDIR/$(dirname -- "$dest")"
        cp -a "$src" "$APPDIR/$dest"
    fi
}
# release bundles ship no docs; THIRD_PARTY_NOTICES.md is the one .md exception (with LICENSE)
is_release_doc() {
    case "$1" in
        *.md) [ "$(basename -- "$1")" != "THIRD_PARTY_NOTICES.md" ] ;;
        *) return 1 ;;
    esac
}
# copy a repo dir's tracked files only: gitignored scripts/.env and __pycache__ stay out
take_tree() {
    local dest=$1 rel=$2 f bytes=0
    local -a files=() wanted=() present=() absent=()
    if [ ! -d "$REPO/$rel" ]; then missing "$dest/ <- $REPO/$rel/"; return 0; fi
    if [ -n "${TAKEN[$dest]+x}" ]; then return 0; fi
    mapfile -d '' -t files < <(git -C "$REPO" ls-files -z -- "$rel")
    for f in "${files[@]}"; do
        if is_excluded "$f"; then continue; fi
        wanted+=("$f")
    done
    for f in "${wanted[@]}"; do
        if [ -e "$REPO/$f" ] || [ -L "$REPO/$f" ]; then
            if is_release_doc "$f"; then continue; fi
            present+=("$f")
        else absent+=("$f"); fi
    done
    if [ ${#absent[@]} -gt 0 ]; then
        note "take_tree: $rel: ${#present[@]}/${#wanted[@]} tracked files on disk; skipping ${absent[*]:0:5}"
    fi
    if [ ${#present[@]} -eq 0 ]; then missing "$dest/ <- git ls-files $rel in $REPO"; return 0; fi
    TAKEN[$dest]=1
    for f in "${present[@]}"; do bytes=$((bytes + $(size_of "$REPO/$f"))); done
    record "$bytes" "$dest/"
    if [ "$PLAN" = 0 ]; then
        # tar member names keep their $rel/ prefix; extract beside $dest so
        # usr/share/afterglow/scripts gets scripts/build.py, not scripts/scripts/
        mkdir -p "$APPDIR/$(dirname -- "$dest")"
        printf '%s\0' "${present[@]}" | tar -C "$REPO" --null -T - -cf - | tar -C "$APPDIR/$(dirname -- "$dest")" -xf -
    fi
}
take_optional() {
    if [ -e "$2" ]; then take_file "$1" "$2"; fi
}

# true when the host supplies the shared library: glibc, libstdc++/libgcc_s, the
# desktop/WSI stack and the GPU driver stack (see README "Libraries: bundled vs host")
is_host_lib() {
    case "$1" in
        libxcb-xkb.so*) return 1 ;;
        ld-linux*|linux-vdso*|libc.so*|libm.so*|libmvec.so*|libpthread.so*|libdl.so*|librt.so*| \
        libresolv.so*|libutil.so*|libanl.so*|libnsl.so*|libthread_db.so*|libBrokenLocale.so*| \
        libstdc++.so*|libgcc_s.so*) return 0 ;;
        libvulkan.so*|libwayland-*|libxkbcommon.so*|libX11*|libxcb*|libfontconfig*|libfreetype*|libasound*) return 0 ;;
        libdrm*|libgbm*|libEGL*|libGL*|libglapi*|libLLVM*|libelf*|libudev*|libxshmfence*| \
        libexpat*|libzstd*|libz.so*|liblzma*|libbz2*|libffi*|libXau*|libXdmcp*) return 0 ;;
    esac
    return 1
}

soname_of() {
    local s
    s=$(readelf -d "$1" 2>/dev/null | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p' | head -n1) || true
    if [ -z "$s" ]; then s=$(basename -- "$1"); fi
    printf '%s' "$s"
}

# relpath <from-dir> <to-path> (both absolute): symlink target for a relocatable AppDir
relpath() {
    if command -v realpath >/dev/null 2>&1; then
        realpath -m --relative-to="$1" "$2"
    else
        printf '%s/%s' "$(printf '%s' "$1" | sed 's|[^/][^/]*|..|g')" "$(basename -- "$2")"
    fi
}

# bundle_closure <mode> <src-lib> : add src-lib and its ldd closure
#   mode=private : into usr/lib/llvm-18/lib, skip only glibc
#   mode=runtime : into usr/lib, skip the host list
bundle_closure() {
    local mode=$1 src=$2 destdir f out line dep base first=1
    local -a queue=("$src") seen=()
    if [ "$mode" = private ]; then destdir="usr/lib/llvm-18/lib"; else destdir="usr/lib"; fi
    while [ ${#queue[@]} -gt 0 ]; do
        f=${queue[0]}; queue=("${queue[@]:1}")
        local real; real=$(readlink -f -- "$f" 2>/dev/null || printf '%s' "$f")
        [ -f "$real" ] || continue
        base=$(basename -- "$real")
        case " ${seen[*]-} " in *" $base "*) continue ;; esac
        seen+=("$base")
        if [ "$mode" = private ]; then
            case "$base" in ld-linux*|linux-vdso*|libc.so*|libm.so*|libmvec.so*|libpthread.so*|libdl.so*|librt.so*|libresolv.so*|libutil.so*|libanl.so*|libnsl.so*|libthread_db.so*) continue ;; esac
        else
            if is_host_lib "$base"; then continue; fi
        fi
        # Bound the closure to files inside the host root (or a fake test root);
        # never copy /nix/store or other host paths outside it.
        if [ "$first" = 0 ]; then
            case "$real" in
                "$HOST_ROOT"/*) ;;
                *) continue ;;
            esac
            take_file "$destdir/$base" "$real"
            # SONAME link in both modes: private deps (libLLVM-18.so.1, ...) load by SONAME too
            if [ "$PLAN" = 0 ]; then
                local soname
                soname=$(soname_of "$real")
                if [ -n "$soname" ] && [ "$soname" != "$base" ]; then
                    ln -sfn "$base" "$APPDIR/$destdir/$soname"
                fi
            fi
        fi
        first=0
        while IFS= read -r line; do
            dep=$(printf '%s\n' "$line" | sed -n 's/.*=> \(\/[^ ]*\) .*/\1/p')
            if [ -z "$dep" ]; then dep=$(printf '%s\n' "$line" | sed -n 's/^[[:space:]]*\(\/[^ ]*\.so[^ ]*\) .*/\1/p'); fi
            [ -n "$dep" ] && [ -f "$dep" ] && queue+=("$dep")
        done < <(ldd "$real" 2>/dev/null || true)
    done
}

# ── 1. checked-in packaging files and produced binaries ─────────────────────
note "source $REPO, root ${HOST_ROOT:-/}, work $WORK"
if [ "$PLAN" = 0 ]; then
    mkdir -p "$WORK"
    rm -rf "$APPDIR"
    mkdir -p "$APPDIR"
fi
take_file "AppRun" "$SCRIPT_DIR/AppRun"
take_file "afterglow.desktop" "$SCRIPT_DIR/afterglow.desktop"
take_file "afterglow.svg" "$REPO/branding/afterglow-sigil.svg"
take_file "usr/bin/afterglow" "$LAUNCHER"
set_runpath "usr/bin/afterglow" "\$ORIGIN/../lib"
# bundle non-host libraries the binary needs; host-list libraries stay on the host
bundle_closure runtime "$LAUNCHER"
take_file "usr/lib/afterglow/afterglow_vk.so" "$VK_SO"

# share/afterglow exactly as flake.nix installPhase builds it (tracked files only)
for d in scripts lifter host third_party branding; do take_tree "usr/share/afterglow/$d" "$d"; done
if [ -d "$REPO/kernels" ]; then
    take_tree "usr/share/afterglow/kernels" "kernels"
fi
for f in gpu/vk/vk_api.h gpu/render/rx_nvn.h gpu/render/nvn_api.h gpu/render/rx_bc7_block.h; do
    take_file "usr/share/afterglow/$f" "$REPO/$f"
done
if [ "$PLAN" = 0 ]; then
    rm -f "$APPDIR/usr/share/afterglow/third_party/a64-kit/lift/liba64emit.so.sha1"
fi
take_file "usr/share/afterglow/third_party/a64-kit/lift/liba64emit.so" "$A64EMIT"
take_file "usr/share/icons/hicolor/scalable/apps/afterglow.svg" "$REPO/branding/afterglow-sigil.svg"
take_file "usr/share/applications/afterglow.desktop" "$SCRIPT_DIR/afterglow.desktop"
take_file "usr/share/licenses/afterglow/LICENSE" "$REPO/LICENSE"
take_file "usr/share/licenses/afterglow/THIRD_PARTY_NOTICES.md" "$REPO/THIRD_PARTY_NOTICES.md"
# Generated where the exact source for this build can be downloaded from.
SOURCE_DEST="usr/share/licenses/afterglow/SOURCE"
if [ "$PLAN" = 1 ]; then
    source_bytes=$(python3 "$REPO/scripts/ci/source_notice.py" --repo "$REPO" | wc -c) || die "SOURCE generation failed"
    record "$source_bytes" "$SOURCE_DEST"
else
    mkdir -p "$APPDIR/usr/share/licenses/afterglow"
    python3 "$REPO/scripts/ci/source_notice.py" --repo "$REPO" --out "$APPDIR/$SOURCE_DEST" || die "SOURCE generation failed"
    record "$(size_of "$APPDIR/$SOURCE_DEST")" "$SOURCE_DEST"
fi

if [ "$SKIP_TOOLCHAIN" = 1 ]; then
    note "GUI-only AppDir: no clang/python/sysroot"
else
    # ── 2. system toolchain binaries and private libraries ──────────────────
    host_tool() { # host_tool <name> : first of llvm-18/bin, usr/bin, usr/bin/<name>-18
        local n=$1 p
        for p in "$(rp "/usr/lib/llvm-18/bin/$n")" "$(rp "/usr/bin/$n")" "$(rp "/usr/bin/$n-18")"; do
            if [ -x "$p" ]; then printf '%s' "$p"; return 0; fi
        done
        return 0
    }
    CLANG=$(host_tool clang)
    CLANGXX=$(host_tool clang++)
    LDLLD=$(host_tool ld.lld)
    CXXFILT=$(host_tool llvm-cxxfilt)
    PKGCONF=$(host_tool pkg-config)
    [ -n "$CLANG" ] || missing "clang in /usr/lib/llvm-18/bin or /usr/bin"
    [ -n "$CLANGXX" ] || missing "clang++ in /usr/lib/llvm-18/bin or /usr/bin"
    [ -n "$LDLLD" ] || missing "ld.lld in /usr/lib/llvm-18/bin or /usr/bin"
    [ -n "$CXXFILT" ] || missing "llvm-cxxfilt in /usr/lib/llvm-18/bin or /usr/bin"
    [ -n "$PKGCONF" ] || missing "pkg-config in /usr/bin"
    if [ -n "$CLANG" ]; then
        take_file "usr/lib/llvm-18/bin/clang" "$CLANG"
        bundle_closure private "$CLANG"
    fi
    if [ -n "$CLANGXX" ]; then take_file "usr/lib/llvm-18/bin/clang++" "$CLANGXX"; bundle_closure private "$CLANGXX"; fi
    if [ -n "$LDLLD" ]; then take_file "usr/lib/llvm-18/bin/ld.lld" "$LDLLD"; bundle_closure private "$LDLLD"; fi
    if [ -n "$CXXFILT" ]; then take_file "usr/lib/llvm-18/bin/llvm-cxxfilt" "$CXXFILT"; bundle_closure private "$CXXFILT"; fi
    if [ -n "$PKGCONF" ]; then
        take_file "usr/bin/pkg-config" "$PKGCONF"
        set_runpath "usr/bin/pkg-config" "\$ORIGIN/../lib"
        bundle_closure runtime "$PKGCONF"
    fi
    for n in clang clang++ ld.lld llvm-cxxfilt; do
        set_runpath "usr/lib/llvm-18/bin/$n" "\$ORIGIN/../lib"
    done
    # the launcher's tuning: llvm-profdata and what -fprofile-generate links; without them only the tuning is missing
    PROFDATA=$(host_tool llvm-profdata)
    PROFILE_RT=""
    for f in linux/libclang_rt.profile-x86_64.a x86_64-pc-linux-gnu/libclang_rt.profile.a; do
        if [ -f "$(rp "/usr/lib/llvm-18/lib/clang/18/lib/$f")" ]; then PROFILE_RT=$f; break; fi
    done
    if [ -n "$PROFDATA" ] && [ -n "$PROFILE_RT" ]; then
        take_file "usr/lib/llvm-18/bin/llvm-profdata" "$PROFDATA"
        bundle_closure private "$PROFDATA"
        set_runpath "usr/lib/llvm-18/bin/llvm-profdata" "\$ORIGIN/../lib"
        take_file "usr/lib/llvm-18/lib/clang/18/lib/$PROFILE_RT" "$(rp "/usr/lib/llvm-18/lib/clang/18/lib/$PROFILE_RT")"
    else
        PROFDATA=""
        note "no llvm-profdata or libclang_rt.profile (libclang-rt-18-dev): the launcher's tuning will be unavailable"
    fi

    # clang resource headers: /usr/lib/llvm-18/lib/clang/18/include
    take_dir "usr/lib/llvm-18/lib/clang/18/include" "$(rp "/usr/lib/llvm-18/lib/clang/18/include")"

    # wrappers: bundled binaries, bundled private libs, baseline sysroot
    gen_wrapper() { # gen_wrapper <name> <extra clang args or "">
        local name=$1 extra=$2 dest="$APPDIR/usr/bin/$1"
        if [ "$PLAN" = 1 ]; then record 200 "usr/bin/$name (wrapper)"; return 0; fi
        mkdir -p "$APPDIR/usr/bin"
        cat > "$dest" <<EOF
#!/bin/sh
# generated by packaging/appimage/make_appimage.sh: bundled $name
here=\$(CDPATH= cd -- "\$(dirname -- "\$0")/.." && pwd)
exec "\$here/lib/llvm-18/bin/$name"$extra "\$@"
EOF
        chmod 755 "$dest"
        record 200 "usr/bin/$name (wrapper)"
    }
    gen_wrapper clang ' --sysroot="$here/lib/llvm-18/sysroot" --gcc-toolchain="$here/lib/llvm-18/sysroot/usr"'
    gen_wrapper clang++ ' --sysroot="$here/lib/llvm-18/sysroot" --gcc-toolchain="$here/lib/llvm-18/sysroot/usr"'
    gen_wrapper ld.lld ''
    gen_wrapper llvm-cxxfilt ''
    if [ -n "$PROFDATA" ]; then gen_wrapper llvm-profdata ''; fi

    # ── 3. baseline sysroot: headers, glibc/gcc link inputs, .pc, Vulkan ────
    take_dir "$SYSREL/usr/include" "$(rp /usr/include)"
    # /usr/include/clang/{18,18.1.3}/include are relative symlinks into
    # /usr/lib/llvm-18/lib/clang that dangle inside the sysroot; clang reads its
    # resource dir at usr/lib/llvm-18/lib/clang/18/include in the AppDir instead
    if [ "$PLAN" = 0 ]; then rm -rf "$SYS/usr/include/clang"; fi
    SYS_LIB="$SYS/usr/lib/x86_64-linux-gnu"
    SYS_GCC="$SYS/usr/lib/gcc/x86_64-linux-gnu/13"
    sys_lib() { take_file "$SYSREL/usr/lib/x86_64-linux-gnu/$1" "$(rp "/usr/lib/x86_64-linux-gnu/$1")"; }
    sys_gcc() { take_file "$SYSREL/usr/lib/gcc/x86_64-linux-gnu/13/$1" "$(rp "/usr/lib/gcc/x86_64-linux-gnu/13/$1")"; }
    for f in crt1.o crti.o crtn.o Scrt1.o gcrt1.o rcrt1.o libc.so libc_nonshared.a \
             libc.so.6 libm.so libm.so.6 libmvec.so.1 libmvec.so ld-linux-x86-64.so.2 \
             libpthread.a libdl.a librt.a libresolv.a libutil.a libanl.a \
             libpthread.so.0 libdl.so.2 librt.so.1 libm.a libzstd.so; do
        sys_lib "$f"
    done
    # link-time only: -lzstd resolves inside the sysroot, while libzstd.so.1 is a host library (is_host_lib)
    take_optional "$SYSREL/usr/lib/x86_64-linux-gnu/libzstd.a" "$(rp "/usr/lib/x86_64-linux-gnu/libzstd.a")"
    for f in crtbegin.o crtbeginS.o crtbeginT.o crtend.o crtendS.o \
             libgcc.a libgcc_eh.a libatomic.a libstdc++.a; do
        sys_gcc "$f"
    done
    # Ubuntu's libc.so/libm.so linker scripts name /lib/... and /lib64/ld-linux-*.so.2;
    # lld prepends --sysroot to those, so the sysroot needs both roots as links
    if [ "$PLAN" = 0 ]; then
        mkdir -p "$SYS/lib" "$SYS/lib64"
        ln -sfn ../usr/lib/x86_64-linux-gnu "$SYS/lib/x86_64-linux-gnu"
        ln -sfn ../usr/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2 "$SYS/lib64/ld-linux-x86-64.so.2"
    fi
    # HOS_GCC_DIR for scripts/build.py: <dir>/lib/libatomic.a
    take_file "usr/lib/gcc/lib/libatomic.a" "$(rp /usr/lib/gcc/x86_64-linux-gnu/13/libatomic.a)"

    # .pc files: copied into the sysroot and relocated with ${pcfiledir}
    PC_SRC="$(rp /usr/lib/x86_64-linux-gnu/pkgconfig)"
    PC_DST="$SYS/usr/lib/x86_64-linux-gnu/pkgconfig"
    for pc in libavcodec libavutil libswscale libswresample opus openssl libssl libcrypto sdl2 zlib libzstd; do
        if [ -f "$PC_SRC/$pc.pc" ]; then
            take_file "$SYSREL/usr/lib/x86_64-linux-gnu/pkgconfig/$pc.pc" "$PC_SRC/$pc.pc"
            if [ "$PLAN" = 0 ]; then
                sed -i -e 's|^prefix=/usr$|prefix=${pcfiledir}/../../..|' -e 's|/usr/|${prefix}/|g' "$PC_DST/$pc.pc"
            fi
        elif [ "$pc" != zlib ]; then
            missing "$SYSREL/usr/lib/x86_64-linux-gnu/pkgconfig/$pc.pc"
        fi
    done

    # Vulkan / SPIR-V / VMA headers and build_vk.py's four directories
    take_dir "$SYSREL/usr/vulkan/include/vulkan" "$(rp /usr/include/vulkan)"
    SPIRV_SRC=""
    for cand in "$(rp /usr/include/spirv)" "$(rp /usr/include/spirv-headers/spirv)"; do
        if [ -f "$cand/unified1/spirv.h" ]; then SPIRV_SRC=$cand; break; fi
    done
    if [ -n "$SPIRV_SRC" ]; then
        take_dir "$SYSREL/usr/spirv-headers/include/spirv" "$SPIRV_SRC"
    else
        missing "$SYSREL/usr/spirv-headers/include/spirv/unified1/spirv.h"
    fi
    if [ -z "$VMA_INCLUDE" ]; then
        for cand in "$(rp /usr/include/vk_mem_alloc.h)" "$(rp /usr/include/vma/vk_mem_alloc.h)" \
                    "$REPO/gpu/vk/compat/vma_direct/include/vk_mem_alloc.h"; do
            if [ -f "$cand" ]; then VMA_INCLUDE=$cand; break; fi
        done
    fi
    if [ -n "$VMA_INCLUDE" ]; then
        take_file "$SYSREL/usr/vma/include/vk_mem_alloc.h" "$VMA_INCLUDE"
    else
        missing "$SYSREL/usr/vma/include/vk_mem_alloc.h"
    fi
    if [ "$PLAN" = 0 ]; then mkdir -p "$SYS/usr/vulkan-loader/lib"; fi

    # ── 4. bundled runtime libs: FFmpeg, Opus, OpenSSL, SDL2 ────────────────
    LIB_SRC="$(rp /usr/lib/x86_64-linux-gnu)"
    LINK_LIBS=(libavcodec.so libavutil.so libswscale.so libswresample.so libopus.so libssl.so libcrypto.so libSDL2.so)
    STATIC_LIBS=(libavcodec.a libavutil.a libswscale.a libswresample.a libopus.a libssl.a libcrypto.a libSDL2.a)
    if [ "$PLAN" = 0 ]; then mkdir -p "$APPDIR/usr/lib" "$SYS_LIB"; fi
    for name in "${LINK_LIBS[@]}"; do
        src="$LIB_SRC/$name"
        if [ ! -e "$src" ]; then missing "usr/lib/$name (host $src)"; continue; fi
        real=$(readlink -f -- "$src")
        base=$(basename -- "$real")
        soname=$(soname_of "$real")
        take_file "usr/lib/$base" "$real"
        if [ "$PLAN" = 0 ]; then
            [ "$soname" = "$base" ] || ln -sfn "$base" "$APPDIR/usr/lib/$soname"
            [ "$name" = "$base" ] || [ "$name" = "$soname" ] || ln -sfn "$soname" "$APPDIR/usr/lib/$name"
            # sysroot lookup for -l<name>; the linked game uses rpath $ORIGIN/lib
            rel=$(relpath "$SYS_LIB" "$APPDIR/usr/lib/$soname")
            ln -sfn "$rel" "$SYS_LIB/$name"
            [ "$soname" = "$name" ] || ln -sfn "$rel" "$SYS_LIB/$soname"
        fi
        bundle_closure runtime "$real"
    done
    # static archives stay in the sysroot (link-time only), still bundled
    for name in "${STATIC_LIBS[@]}"; do
        take_optional "$SYSREL/usr/lib/x86_64-linux-gnu/$name" "$LIB_SRC/$name"
    done
    # link-time symlinks for static archives: clang with --sysroot already searches SYS_LIB

    # ── 5. portable python3 + lz4 ────────────────────────────────────────────
    if [ -z "$PYTHON_DIR" ]; then
        PYTHON_DIR="$CACHE/python-standalone"
    fi
    if [ ! -d "$PYTHON_DIR" ] && [ "$PLAN" = 1 ]; then
        note "python: would download $PINNED_PYTHON_URL (59846364 bytes packed)"
        record 59846364 "usr/lib/python-standalone/ (pinned python-build-standalone 3.12 + lz4, unpacked size to be measured)"
    elif [ ! -d "$PYTHON_DIR" ] && [ "$SKIP_DOWNLOAD" = 1 ]; then
        missing "python: $PYTHON_DIR (download it once or pass --python-dir)"
    else
        if [ ! -d "$PYTHON_DIR" ]; then
            mkdir -p "$CACHE"
            tarball="$CACHE/cpython-3.12.16+20261215-x86_64-unknown-linux-gnu-install_only.tar.gz"
            curl -fL --retry 3 -o "$tarball" "$PINNED_PYTHON_URL"
            echo "$PINNED_PYTHON_SHA256  $tarball" | sha256sum -c - >/dev/null
            rm -rf "$PYTHON_DIR"
            mkdir -p "$PYTHON_DIR"
            tar -xzf "$tarball" -C "$PYTHON_DIR" --strip-components=1
        fi
        take_dir "usr/lib/python-standalone" "$PYTHON_DIR"
        if [ "$PLAN" = 0 ]; then
            ln -sfn ../lib/python-standalone/bin/python3 "$APPDIR/usr/bin/python3"
            PY="$APPDIR/usr/lib/python-standalone/bin/python3"
            SITE="$APPDIR/usr/lib/python-standalone/lib/python3.12/site-packages"
            if ! "$PY" -c 'import lz4.block' >/dev/null 2>&1; then
                wheel="$CACHE/$(basename -- "$PINNED_LZ4_URL")"
                if [ ! -f "$wheel" ] && [ "$SKIP_DOWNLOAD" = 1 ]; then
                    missing "lz4 wheel: $wheel (or pass a --python-dir that already has lz4)"
                else
                    if [ ! -f "$wheel" ]; then
                        mkdir -p "$CACHE"
                        curl -fL --retry 3 -o "$wheel" "$PINNED_LZ4_URL"
                    fi
                    echo "$PINNED_LZ4_SHA256  $wheel" | sha256sum -c - >/dev/null
                    mkdir -p "$SITE"
                    if command -v unzip >/dev/null 2>&1; then
                        unzip -qo "$wheel" -d "$SITE"
                    else
                        python3 -m zipfile -e "$wheel" "$SITE"
                    fi
                fi
            fi
            if [ ${#MISSING[@]} -eq 0 ] && ! "$PY" -c 'import lz4.block' >/dev/null 2>&1; then
                missing "portable python at $PY cannot import lz4.block"
            fi
        fi
    fi
fi

# ── 6. report and write runtime bits ────────────────────────────────────────
if [ ${#MISSING[@]} -gt 0 ]; then
    for m in "${MISSING[@]}"; do echo "missing: $m" >&2; done
    die "${#MISSING[@]} required input(s) missing"
fi
if [ "$PLAN" = 1 ]; then
    echo "plan: $COUNT entries, $TOTAL bytes ($((TOTAL / 1048576)) MiB) before downloads/compression"
    exit 0
fi

# bundled libs resolve each other through their own DT_RUNPATH ($ORIGIN), never a global
# LD_LIBRARY_PATH; build.py copies these files into <work>/lib, so the game's lib dir inherits it
for d in usr/lib usr/lib/llvm-18/lib; do
    [ -d "$APPDIR/$d" ] || continue
    while IFS= read -r -d '' f; do
        set_runpath "${f#"$APPDIR/"}" "\$ORIGIN"
    done < <(find "$APPDIR/$d" -maxdepth 1 -type f \( -name '*.so' -o -name '*.so.*' \) -print0)
done

# AppRun mode bit (cp -a kept the checked-in mode; make sure)
chmod 755 "$APPDIR/AppRun" "$APPDIR/usr/bin/afterglow"
APPDIR_BYTES=$(du -sb "$APPDIR" | cut -f1)
note "AppDir: $APPDIR_BYTES bytes ($((APPDIR_BYTES / 1048576)) MiB)"

if [ "$NO_IMAGE" = 1 ]; then
    note "AppDir ready at $APPDIR (--no-image)"
    exit 0
fi

if [ -z "$APPIMAGETOOL" ]; then
    APPIMAGETOOL="$CACHE/appimagetool-x86_64.AppImage"
    if [ ! -f "$APPIMAGETOOL" ]; then
        if [ "$SKIP_DOWNLOAD" = 1 ]; then
            die "appimagetool missing at $APPIMAGETOOL (or pass --appimagetool)"
        fi
        mkdir -p "$CACHE"
        curl -fL --retry 3 -o "$APPIMAGETOOL" "$PINNED_APPIMAGETOOL_URL"
    fi
    echo "$PINNED_APPIMAGETOOL_SHA256  $APPIMAGETOOL" | sha256sum -c - >/dev/null
    chmod 755 "$APPIMAGETOOL"
fi
[ -x "$APPIMAGETOOL" ] || die "appimagetool not executable: $APPIMAGETOOL"
mkdir -p "$(dirname -- "$OUT")"
# SOURCE_DATE_EPOCH makes the squashfs timestamps deterministic; the outer image
# is the pinned runtime + squashfs. APPIMAGE_EXTRACT_AND_RUN avoids needing FUSE.
ARCH=x86_64 SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-0}" APPIMAGE_EXTRACT_AND_RUN=1 \
    "$APPIMAGETOOL" --no-appstream --comp zstd "$APPDIR" "$OUT"
note "wrote $OUT ($(stat -c %s "$OUT") bytes)"
