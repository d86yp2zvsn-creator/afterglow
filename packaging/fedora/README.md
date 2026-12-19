# Fedora COPR packaging

COPR builds from the two sources named in `afterglow.spec`:

1. `afterglow-0.3.6.tar.gz`: the upstream `v0.3.6` tag archive, extracted as
   `afterglow/`.
2. `afterglow-0.3.6-vendor.tar.xz`: generated once from the source root with
   `cargo vendor --locked --manifest-path tools/launcher/Cargo.toml vendor`
   followed by `tar -cJf afterglow-0.3.6-vendor.tar.xz vendor`.

Upload both to the COPR lookaside (or host them beside the spec), then submit
the spec. `%prep` writes `.cargo/config.toml` pointing at the extracted vendor
tree; `%build` and `%check` run offline with `--locked`.

Fedora 44/45/Rawhide have no `sdl3`/`sdl3-devel` package; `sdl2-compat-devel`
provides `pkg-config sdl2`, and the game falls back to SDL2. The spec uses
`ffmpeg-free-devel` so a default COPR chroot needs no RPM Fusion; the free
package supplies the VP8, VP9 and AV1 decoders Afterglow uses. `gcc` in the
target release owns `libatomic.a` and `%check` verifies `gcc
-print-file-name=libatomic.a`; do not require the retired `libatomic-static`.

`desktop-file-utils` supplies `desktop-file-validate` for `%check`. The shared
installer writes `/usr/bin/{afterglow,afterglow-launcher,ag_launcher}` wrappers
and puts the real binaries in `%{_libdir}/afterglow` (`/usr/lib64/afterglow` on
Fedora), with the wrappers exporting `AFTERGLOW_PACKAGED_VK` accordingly.
