Name:           afterglow
Version:        0.3.6
Release:        1%{?dist}
Summary:        Native port of The Duskbloods by static recompilation

License:        GPL-3.0-or-later
URL:            https://git.duskbluds.com/extremelysry/afterglow
ExclusiveArch:  x86_64

# Upload both files to the COPR lookaside:
#   Source0: the upstream v0.3.6 tag tarball, extracted as afterglow/
#   Source1: created from the source root with
#     cargo vendor --locked --manifest-path tools/launcher/Cargo.toml vendor
#     tar -cJf afterglow-0.3.6-vendor.tar.xz vendor
Source0:        %{name}-%{version}.tar.gz
Source1:        %{name}-%{version}-vendor.tar.xz

BuildRequires:  rust >= 1.100.0
BuildRequires:  cargo >= 1.100.0
BuildRequires:  clang
BuildRequires:  lld
BuildRequires:  llvm
BuildRequires:  pkgconf-pkg-config
BuildRequires:  python3
BuildRequires:  python3-lz4
BuildRequires:  gcc
BuildRequires:  libatomic
BuildRequires:  sdl2-compat-devel
BuildRequires:  ffmpeg-free-devel
BuildRequires:  opus-devel
BuildRequires:  openssl-devel
BuildRequires:  vulkan-headers
BuildRequires:  spirv-headers-devel
BuildRequires:  vulkan-loader-devel
BuildRequires:  wayland-devel
BuildRequires:  libxkbcommon-devel
BuildRequires:  libxkbcommon-x11-devel
BuildRequires:  fontconfig-devel
BuildRequires:  freetype-devel
BuildRequires:  libxcb-devel
BuildRequires:  libX11-devel
BuildRequires:  alsa-lib-devel
BuildRequires:  desktop-file-utils

# The package compiles the game at run time from the user's own dump, so the
# compiler, Python/lz4, headers and pkg-config files are runtime requirements.
Requires:       python3
Requires:       python3-lz4
Requires:       clang
Requires:       lld
Requires:       llvm
Requires:       pkgconf-pkg-config
Requires:       gcc
Requires:       libatomic
Requires:       sdl2-compat
Requires:       ffmpeg-free
Requires:       ffmpeg-free-devel
Requires:       opus
Requires:       opus-devel
Requires:       openssl
Requires:       openssl-devel
Requires:       vulkan-headers
Requires:       spirv-headers-devel
Requires:       vulkan-loader
Requires:       vulkan-loader-devel
Requires:       wayland
Requires:       wayland-devel
Requires:       libxkbcommon
Requires:       libxkbcommon-devel
Requires:       libxkbcommon-x11
Requires:       libxkbcommon-x11-devel
Requires:       fontconfig
Requires:       fontconfig-devel
Requires:       freetype
Requires:       freetype-devel
Requires:       libxcb
Requires:       libxcb-devel
Requires:       libX11
Requires:       libX11-devel
Requires:       alsa-lib
Requires:       alsa-lib-devel
Requires:       zstd

%description
Afterglow is a native port of The Duskbloods made by static recompilation.
This package ships the launcher, the Vulkan renderer and the runtime build
scripts. The game is lifted and built from the user's own game dump into a
writable WORK_DIR at run time; no game code or assets are included.

%prep
%autosetup -n %{name}
tar -xJf %{SOURCE1} -C .
mkdir -p .cargo
cat > .cargo/config.toml <<EOF
[source.crates-io]
replace-with = "vendored-sources"
[source.vendored-sources]
directory = "$PWD/vendor"
EOF

%build
export CARGO_HOME="%{_builddir}/cargo-home"
export CARGO_NET_OFFLINE=true
export CARGO_TARGET_DIR="%{_builddir}/cargo-target"
export VULKAN_HEADERS_DIR=/usr
export SPIRV_HEADERS_DIR=/usr
export VMA_DIR="$PWD/gpu/vk/compat/vma_direct"
export WORK_DIR="$PWD/work"
mkdir -p "$WORK_DIR/vk-loader-empty/lib"
export VULKAN_LOADER_DIR="$WORK_DIR/vk-loader-empty"

# Fedora's gcc supplies the static libatomic archive through
# gcc -print-file-name=libatomic.a; no GCC-directory override is needed.
python3 scripts/build_vk.py -j %{_smp_build_ncpus}
python3 -c 'import sys; sys.path[:0] = ["third_party/a64-kit/lift"]; import build_emit; build_emit.build()'
cargo build --release --locked --offline --manifest-path tools/launcher/Cargo.toml

%check
desktop-file-validate packaging/common/afterglow-launcher.desktop
python3 -m unittest tests.test_pac
atomic="$(gcc -print-file-name=libatomic.a)"
case "$atomic" in
  /*) ;;
  *) echo "libatomic.a not found (gcc -print-file-name=libatomic.a -> $atomic)" >&2; exit 1 ;;
esac
test -f "$atomic"
CARGO_HOME="%{_builddir}/cargo-home" CARGO_TARGET_DIR="%{_builddir}/cargo-target" \
  cargo test --release --locked --offline --manifest-path tools/launcher/Cargo.toml

%install
packaging/fhs/install_fhs.sh \
  --destdir %{buildroot} \
  --prefix /usr \
  --libdir %{_libdir} \
  --repo "$PWD" \
  --work "$PWD/work" \
  --launcher-dir "%{_builddir}/cargo-target/release" \
  --vk-so "$PWD/work/afterglow_vk.so" \
  --a64emit-so "$PWD/third_party/a64-kit/lift/liba64emit.so"

%files
%license %{_licensedir}/%{name}/LICENSE
%{_bindir}/afterglow
%{_bindir}/afterglow-launcher
%{_bindir}/ag_launcher
%{_libdir}/afterglow/
%{_datadir}/afterglow/
%{_datadir}/applications/afterglow-launcher.desktop
%{_datadir}/icons/hicolor/scalable/apps/afterglow-launcher.svg

%changelog
* Thu Dec 17 2026 Afterglow packagers <github.cope930@passmail.com> - 0.3.6-1
- Initial COPR package
