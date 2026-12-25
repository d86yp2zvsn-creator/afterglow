#!/usr/bin/env bash
# Stage a CI-built Ubuntu 24.04 amd64 binary .deb for Afterglow.
set -euo pipefail

usage() {
  cat <<'EOF'
usage: packaging/deb/make_deb.sh VERSION ARCH OUTPUT.deb [installer options]

  VERSION   Debian package version, e.g. 0.3.6-1
  ARCH      package architecture, e.g. amd64
  OUTPUT    path to the .deb to create

Every further argument is passed to packaging/fhs/install_fhs.sh, which owns the
tree layout options (--repo, --work, --launcher-dir, --vk-so, --a64emit-so, ...)
and their defaults: the checkout that holds this script, its work/ directory,
tools/launcher/target/release and third_party/a64-kit/lift. --destdir, --prefix
and --libdir are set here and cannot be overridden.

This script expects a prebuilt tree (afterglow_vk.so, liba64emit.so, both
launchers) and dpkg-deb on PATH. It does not compile anything.
EOF
}

die() { printf 'make_deb.sh: %s\n' "$*" >&2; exit 1; }

case "${1:-}" in -h|--help) usage; exit 0 ;; esac
if [ "$#" -lt 3 ]; then usage >&2; exit 2; fi

VERSION="$1"
ARCH="$2"
OUTPUT="$3"
shift 3

[ -n "$VERSION" ] || die "VERSION is empty"
[ -n "$ARCH" ] || die "ARCH is empty"
[ -n "$OUTPUT" ] || die "OUTPUT is empty"
command -v dpkg-deb >/dev/null 2>&1 || die "dpkg-deb not found on PATH"

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
INSTALLER="$(cd -- "$script_dir/../.." && pwd)/packaging/fhs/install_fhs.sh"
[ -x "$INSTALLER" ] || die "shared installer not executable: $INSTALLER"

out_dir="$(dirname -- "$OUTPUT")"
mkdir -p "$out_dir"
out_dir="$(cd -- "$out_dir" && pwd)"
OUTPUT="$out_dir/$(basename -- "$OUTPUT")"
STAGE="$out_dir/.afterglow-deb-stage.$$"
# refuse before the trap exists, or the cleanup would delete a pre-existing path
[ ! -e "$STAGE" ] || die "staging path already exists: $STAGE"
cleanup() { rm -rf "$STAGE"; }
trap cleanup EXIT INT TERM
mkdir -p "$STAGE/DEBIAN"

"$INSTALLER" "$@" --destdir "$STAGE" --prefix /usr --libdir /usr/lib

installed_size="$(du -sk "$STAGE/usr" | awk '{print $1}')"
cat > "$STAGE/DEBIAN/control" <<EOF
Package: afterglow
Version: $VERSION
Section: games
Priority: optional
Architecture: $ARCH
Maintainer: Afterglow packagers <github.cope930@passmail.com>
Installed-Size: $installed_size
Homepage: https://git.duskbluds.com/Afterglow/afterglow
Depends: bash, python3, python3-lz4, clang, lld, llvm, pkg-config, gcc, libgcc-13-dev | libgcc-14-dev, libsdl2-dev, libavcodec-dev, libavutil-dev, libswscale-dev, libswresample-dev, libopus-dev, libssl-dev, libvulkan-dev, spirv-headers, libwayland-dev, libxkbcommon-dev, libxkbcommon-x11-dev, libfontconfig-dev | libfontconfig1-dev, libfreetype-dev | libfreetype6-dev, libxcb1-dev, libx11-dev, libasound2-dev, libzstd-dev, libsdl2-2.0-0, libvulkan1, libwayland-client0, libxkbcommon0, libxkbcommon-x11-0, libfontconfig1, libfreetype6, libxcb1, libx11-6, libasound2t64 | libasound2, libzstd1, libatomic1
Description: Native port of The Duskbloods by static recompilation
 Afterglow ships the launcher, Vulkan renderer and runtime build scripts.
 The game is lifted and built from the user's own game dump into a writable
 WORK_DIR at run time; no game code or assets are included.
EOF
chmod 644 "$STAGE/DEBIAN/control"

cat > "$STAGE/DEBIAN/postinst" <<'EOF'
#!/bin/sh
set -e
if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -q /usr/share/applications || true
fi
if command -v gtk-update-icon-cache >/dev/null 2>&1; then
  gtk-update-icon-cache -q -t /usr/share/icons/hicolor || true
fi
exit 0
EOF
chmod 755 "$STAGE/DEBIAN/postinst"

cat > "$STAGE/DEBIAN/postrm" <<'EOF'
#!/bin/sh
set -e
if [ "$1" = remove ] || [ "$1" = purge ]; then
  if command -v update-desktop-database >/dev/null 2>&1; then
    update-desktop-database -q /usr/share/applications || true
  fi
  if command -v gtk-update-icon-cache >/dev/null 2>&1; then
    gtk-update-icon-cache -q -t /usr/share/icons/hicolor || true
  fi
fi
exit 0
EOF
chmod 755 "$STAGE/DEBIAN/postrm"

if dpkg-deb --help 2>&1 | grep -q -- '--root-owner-group'; then
  dpkg-deb --root-owner-group --build "$STAGE" "$OUTPUT"
else
  dpkg-deb --build "$STAGE" "$OUTPUT"
fi

printf 'Created %s\n' "$OUTPUT"
