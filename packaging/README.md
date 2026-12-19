# Afterglow packaging

This directory holds the distribution recipes around one shared FHS stage.
The Windows converter bundle and the AppImage generate a `SOURCE` notice with
`scripts/ci/source_notice.py`: it names the exact build commit (from
`AFTERGLOW_GIT_COMMIT` or `git rev-parse HEAD`) and links to that commit's
`.tar.gz`/`.zip` archives at `AFTERGLOW_SOURCE_URL` (or the git remote, then
`https://git.duskbluds.com/extremelysry/afterglow`).


- `fhs/install_fhs.sh` stages a built tree into `DESTDIR` (`PREFIX=/usr`,
  `LIBDIR=/usr/lib` or `/usr/lib64`): wrappers in `/usr/bin` with the runtime
  environment, launchers and renderer in `LIBDIR/afterglow`, shared sources,
  headers, VMA fallback, `liba64emit.so`, empty loader placeholder, desktop
  entry, icon and license.
- `common/afterglow-launcher.desktop` is the single desktop entry used by all
  packages; the icon is `branding/afterglow-sigil.svg`.
- `arch/PKGBUILD` vendors the locked launcher crates in `prepare()`, builds
  offline with `options=('!lto')`, checks `tests.test_pac` and static
  `libatomic.a`, then calls the shared installer.
- `fedora/afterglow.spec` is the COPR recipe: `SOURCE0` tag tarball plus
  `SOURCE1` `cargo vendor --locked` tarball, `ffmpeg-free-devel`,
  `sdl2-compat-devel`, offline cargo, desktop validation and the shared
  installer.
- `deb/make_deb.sh` builds a CI-staged Ubuntu 24.04 amd64 binary `.deb` from
  prebuilt artifacts; `deb/README.md` records the `rustc >= 1.100.0` blocker
  for native trixie/noble source packages.

## Flatpak / Flathub evaluation

Flatpak/Flathub is deliberately deferred/skipped for now:

- `org.freedesktop.Sdk` is build-time only. Afterglow compiles the game at run
  time, so a Flatpak would need clang, lld, Python, headers and a sysroot
  bundled in the runtime, built from source for Flathub (hundreds of MB) and
  kept current outside the SDK.
- Binaries built into `WORK_DIR` link against the Flatpak runtime's glibc, so
  there is no portable `WORK_DIR` outside the sandbox.
- The user's dump folders live outside the sandbox. Either the manifest asks
  for `--filesystem=host` (a Flathub review blocker) or users pass
  document-portal paths, whose `/run/user/.../doc/...` names hit the game's
  path-length limits.
