# Arch Linux packaging

`PKGBUILD` builds the renderer, the A64 emitter and the Rust/gpui launchers from
source, then delegates the `/usr` layout to `packaging/fhs/install_fhs.sh`.

- `prepare()` runs `cargo vendor --locked` once; `build()` and `check()` run with
  `--offline` against that vendor tree. No dependency count is hard-coded.
- `options=('!lto')` keeps makepkg's global LTO flags out of the C/C++ host shims
  and `libz-sys`; the Rust release profile carries no LTO switch.
- `check()` runs `tests.test_pac`, verifies `gcc -print-file-name=libatomic.a`
  resolves an absolute existing archive, and runs the launcher tests offline.
- `sdl2-compat` provides `pkg-config sdl2` on Arch; `sdl3` is kept for the SDL3
  dlopen preference. `vulkan-memory-allocator` is not in the Arch repos, so the
  tree's `gpu/vk/compat/vma_direct` is installed and exported by the wrapper.

Forgejo tag archives unpack to `afterglow/`, so `prepare()`/`build()`/`check()`/
`package()` enter `cd "$pkgname"`; push the `v$pkgver` tag before publishing.

Run `makepkg -s` from this directory after dropping it beside a matching source
tarball or adjusting `source=()` to your mirror; replace `sha256sums=('SKIP')`
with the release checksum before publishing to the AUR.
