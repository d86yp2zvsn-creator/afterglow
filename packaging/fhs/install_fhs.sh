#!/usr/bin/env bash
# Stage Afterglow's FHS layout under DESTDIR. Shared by the Arch, Fedora and
# Debian binary packages; all package-specific build steps stay in their own
# recipes. PREFIX is normally /usr; LIBDIR is /usr/lib or /usr/lib64.
set -euo pipefail

usage() {
  cat <<'EOF'
usage: packaging/fhs/install_fhs.sh [options]

Stages the built Afterglow tree into DESTDIR using the FHS layout.

options:
  --destdir DIR        staging root (default: $DESTDIR or empty)
  --prefix DIR         install prefix (default: /usr)
  --libdir DIR         library directory (default: $PREFIX/lib; e.g. /usr/lib64)
  --repo DIR           source checkout (default: script's repository root)
  --work DIR           build work directory (default: $REPO/work)
  --launcher-dir DIR   directory containing afterglow-launcher and ag_launcher
                       (default: $REPO/tools/launcher/target/release)
  --vk-so FILE         built afterglow_vk.so (default: $WORK_DIR/afterglow_vk.so)
  --a64emit-so FILE    built liba64emit.so
                       (default: $REPO/third_party/a64-kit/lift/liba64emit.so)
  -h, --help           show this help

environment: DESTDIR, PREFIX, LIBDIR, REPO, WORK_DIR and LAUNCHER_DIR stand
for the options above; AFTERGLOW_VK_SO and AFTERGLOW_A64EMIT_SO supply --vk-so
and --a64emit-so.
EOF
}

die() { printf 'install_fhs.sh: %s\n' "$*" >&2; exit 1; }

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO="${REPO:-$(cd -- "$script_dir/../.." && pwd)}"
DESTDIR="${DESTDIR:-}"
PREFIX="${PREFIX:-/usr}"
LIBDIR="${LIBDIR:-}"
WORK_DIR="${WORK_DIR:-}"
LAUNCHER_DIR="${LAUNCHER_DIR:-}"
VK_SO="${AFTERGLOW_VK_SO:-}"
A64EMIT_SO="${AFTERGLOW_A64EMIT_SO:-}"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --destdir) [ "$#" -ge 2 ] || die "--destdir needs a value"; DESTDIR="$2"; shift 2 ;;
    --prefix) [ "$#" -ge 2 ] || die "--prefix needs a value"; PREFIX="$2"; shift 2 ;;
    --libdir) [ "$#" -ge 2 ] || die "--libdir needs a value"; LIBDIR="$2"; shift 2 ;;
    --repo) [ "$#" -ge 2 ] || die "--repo needs a value"; REPO="$2"; shift 2 ;;
    --work) [ "$#" -ge 2 ] || die "--work needs a value"; WORK_DIR="$2"; shift 2 ;;
    --launcher-dir) [ "$#" -ge 2 ] || die "--launcher-dir needs a value"; LAUNCHER_DIR="$2"; shift 2 ;;
    --vk-so) [ "$#" -ge 2 ] || die "--vk-so needs a value"; VK_SO="$2"; shift 2 ;;
    --a64emit-so) [ "$#" -ge 2 ] || die "--a64emit-so needs a value"; A64EMIT_SO="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) die "unknown argument: $1" ;;
  esac
done

case "$PREFIX" in /*) ;; *) die "PREFIX must be absolute: $PREFIX" ;; esac
LIBDIR="${LIBDIR:-$PREFIX/lib}"
case "$LIBDIR" in /*) ;; *) die "LIBDIR must be absolute: $LIBDIR" ;; esac
DESTDIR="${DESTDIR%/}"

WORK_DIR="${WORK_DIR:-$REPO/work}"
LAUNCHER_DIR="${LAUNCHER_DIR:-$REPO/tools/launcher/target/release}"
VK_SO="${VK_SO:-$WORK_DIR/afterglow_vk.so}"
A64EMIT_SO="${A64EMIT_SO:-$REPO/third_party/a64-kit/lift/liba64emit.so}"
LAUNCHER_BIN="$LAUNCHER_DIR/afterglow-launcher"
AG_LAUNCHER_BIN="$LAUNCHER_DIR/ag_launcher"

[ -d "$REPO" ] || die "source checkout not found: $REPO"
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
# only a checkout whose own root is a git work tree gets the tracked-files-only copy
GIT_TOP=""
if [ "$(git -C "$REPO" rev-parse --show-toplevel 2>/dev/null || true)" = "$(cd -- "$REPO" && pwd -P)" ]; then
  GIT_TOP="$REPO"
fi
for f in \
  "$REPO/scripts/afterglow.sh" \
  "$REPO/LICENSE" \
  "$REPO/THIRD_PARTY_NOTICES.md" \
  "$REPO/packaging/common/afterglow-launcher.desktop" \
  "$REPO/branding/afterglow-sigil.svg" \
  "$REPO/gpu/vk/vk_api.h" \
  "$REPO/gpu/render/rx_nvn.h" \
  "$REPO/gpu/render/nvn_api.h" \
  "$REPO/gpu/render/rx_bc7_block.h" \
  "$VK_SO" "$A64EMIT_SO" "$LAUNCHER_BIN" "$AG_LAUNCHER_BIN"
do
  [ -f "$f" ] || die "missing required file: $f"
done
for d in scripts lifter host third_party branding gpu/vk/compat/vma_direct; do
  [ -d "$REPO/$d" ] || die "missing required directory: $REPO/$d"
done

BINDIR="$PREFIX/bin"
DATADIR="$PREFIX/share"
LIBEXECDIR="$LIBDIR/afterglow"
SHAREDIR="$DATADIR/afterglow"
DESKTOPDIR="$DATADIR/applications"
ICONDIR="$DATADIR/icons/hicolor/scalable/apps"
LICENSEDIR="$DATADIR/licenses/afterglow"
ROOT="$DESTDIR"

install -d \
  "$ROOT$BINDIR" "$ROOT$LIBEXECDIR" "$ROOT$SHAREDIR" \
  "$ROOT$DESKTOPDIR" "$ROOT$ICONDIR" "$ROOT$LICENSEDIR"

# Copy a repo subtree by its relative path: a git work tree ships tracked files only, so a dev
# checkout's gitignored scripts/.env and *.so never reach the package; a release tarball keeps cp -a.
copy_tree() {
  local rel="$1" dst="$2" slashes depth f
  mkdir -p "$dst"
  if [ -n "$GIT_TOP" ]; then
    slashes="${rel//[!\/]/}"   # $rel keeps its slashes only, so this is the strip depth - 1
    depth=$(( ${#slashes} + 1 ))
    while IFS= read -r -d '' f; do
      is_excluded "$f" || printf '%s\0' "$f"
    done < <(git -C "$REPO" ls-files -z -- "$rel") \
      | tar -C "$REPO" --null -T - --ignore-failed-read -cf - \
      | tar -C "$dst" --strip-components="$depth" -xf -
  else
    cp -a "$REPO/$rel/." "$dst/"
    while IFS= read -r -d '' f; do
      f="${f#"$dst/"}"
      if is_excluded "$rel/$f"; then rm -f -- "$dst/$f"; fi
    done < <(find "$dst" -type f -print0)
    find "$dst" -mindepth 1 -type d -empty -delete
  fi
  find "$dst" -type d -name __pycache__ -prune -exec rm -rf {} +
  find "$dst" -type f \( -name '*.pyc' -o -name '*.pyo' \) -delete
  find "$dst" -type f -name '*.md' -delete
}

copy_tree scripts "$ROOT$SHAREDIR/scripts"
copy_tree lifter "$ROOT$SHAREDIR/lifter"
copy_tree host "$ROOT$SHAREDIR/host"
copy_tree third_party "$ROOT$SHAREDIR/third_party"
copy_tree branding "$ROOT$SHAREDIR/branding"
copy_tree gpu/vk/compat/vma_direct "$ROOT$SHAREDIR/gpu/vk/compat/vma_direct"

for h in gpu/vk/vk_api.h gpu/render/rx_nvn.h gpu/render/nvn_api.h gpu/render/rx_bc7_block.h; do
  install -Dm644 "$REPO/$h" "$ROOT$SHAREDIR/$h"
done
install -Dm755 "$A64EMIT_SO" "$ROOT$SHAREDIR/third_party/a64-kit/lift/liba64emit.so"
install -d "$ROOT$SHAREDIR/vk-loader-empty/lib"
: > "$ROOT$SHAREDIR/vk-loader-empty/lib/.keep"

install -Dm755 "$VK_SO" "$ROOT$LIBEXECDIR/afterglow_vk.so"
install -Dm755 "$LAUNCHER_BIN" "$ROOT$LIBEXECDIR/afterglow-launcher"
install -Dm755 "$AG_LAUNCHER_BIN" "$ROOT$LIBEXECDIR/ag_launcher"

install -Dm644 "$REPO/packaging/common/afterglow-launcher.desktop" \
  "$ROOT$DESKTOPDIR/afterglow-launcher.desktop"
install -Dm644 "$REPO/branding/afterglow-sigil.svg" \
  "$ROOT$ICONDIR/afterglow-launcher.svg"
install -Dm644 "$REPO/LICENSE" "$ROOT$LICENSEDIR/LICENSE"
install -Dm644 "$REPO/THIRD_PARTY_NOTICES.md" "$ROOT$LICENSEDIR/THIRD_PARTY_NOTICES.md"

emit_export() {
  printf "export %s=\"\${%s:-%s}\"\n" "$1" "$1" "$2"
}

emit_exports() {
  emit_export VULKAN_HEADERS_DIR "$PREFIX"
  emit_export SPIRV_HEADERS_DIR "$PREFIX"
  emit_export VMA_DIR "$SHAREDIR/gpu/vk/compat/vma_direct"
  emit_export VULKAN_LOADER_DIR "$SHAREDIR/vk-loader-empty"
  emit_export AFTERGLOW_PACKAGED_REPO "$SHAREDIR"
  emit_export AFTERGLOW_PACKAGED_VK "$LIBEXECDIR/afterglow_vk.so"
  emit_export AFTERGLOW_A64EMIT "$SHAREDIR/third_party/a64-kit/lift/liba64emit.so"
  printf 'export PYTHONDONTWRITEBYTECODE=1\n'
}

write_launcher_wrapper() {
  local path="$1" target="$2"
  {
    printf '#!/usr/bin/env bash\n'
    printf '# Generated by packaging/fhs/install_fhs.sh; do not edit.\n'
    printf 'set -eu\n'
    emit_exports
    printf 'exec %q "$@"\n' "$target"
  } > "$path"
  chmod 755 "$path"
}

afterglow_wrapper="$ROOT$BINDIR/afterglow"
{
  printf '#!/usr/bin/env bash\n'
  printf '# Generated by packaging/fhs/install_fhs.sh; do not edit.\n'
  emit_exports
  tail -n +2 "$REPO/scripts/afterglow.sh" \
    | sed -e "s|@share@|$SHAREDIR|g" -e "s|@lib@|$LIBEXECDIR|g"
} > "$afterglow_wrapper"
chmod 755 "$afterglow_wrapper"

write_launcher_wrapper "$ROOT$BINDIR/afterglow-launcher" "$LIBEXECDIR/afterglow-launcher"
write_launcher_wrapper "$ROOT$BINDIR/ag_launcher" "$LIBEXECDIR/ag_launcher"

# Keep package trees world-readable and wrappers executable.
find "$ROOT$SHAREDIR" -type d -exec chmod 755 {} +
find "$ROOT$SHAREDIR" -type f -exec chmod u+rw,go+r {} +
chmod 755 "$ROOT$BINDIR/afterglow" "$ROOT$BINDIR/afterglow-launcher" "$ROOT$BINDIR/ag_launcher"
chmod 755 "$ROOT$LIBEXECDIR/afterglow_vk.so" "$ROOT$LIBEXECDIR/afterglow-launcher" "$ROOT$LIBEXECDIR/ag_launcher"

printf 'Staged Afterglow under %s (prefix=%s, libdir=%s)\n' "${DESTDIR:-/}" "$PREFIX" "$LIBDIR"
