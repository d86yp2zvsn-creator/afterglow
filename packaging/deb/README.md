# Debian / Ubuntu binary `.deb`

`make_deb.sh` packages a **prebuilt** Ubuntu 24.04 amd64 tree into a binary
`.deb`; it is meant for CI and does not compile anything. Build the renderer,
`liba64emit.so` and both launcher binaries first (with a pinned Rust >= 1.100.0
on an Ubuntu 24.04/glibc 2.39 host), then run:

```sh
packaging/deb/make_deb.sh 0.3.6-1 amd64 /path/to/afterglow_0.3.6-1_amd64.deb
```

The three positionals are the only options `make_deb.sh` owns; every further
argument is passed to `packaging/fhs/install_fhs.sh`, whose defaults already
point at the checkout that holds the script (`--repo`, `--work`,
`--launcher-dir`, `--vk-so`, `--a64emit-so`). Pass them only to package a tree
built elsewhere:

```sh
packaging/deb/make_deb.sh 0.3.6-1 amd64 out.deb \
  --repo /path/to/source --work /path/to/work --launcher-dir /path/to/release
```

The script stages with `packaging/fhs/install_fhs.sh` into a scratch directory
beside the output (removed on exit; a pre-existing path aborts before staging),
writes `DEBIAN/control` with runtime compilation dependencies and
`postinst`/`postrm` desktop/icon cache hooks, and runs
`dpkg-deb --root-owner-group --build`.

## Why no native source package yet

A native Debian/Ubuntu source package (`debian/` + `dpkg-buildpackage`) is
blocked by Rust availability: Debian trixie, stable-backports, testing/unstable
and Ubuntu 24.04 noble ship `rustc` older than the launcher's required
**rustc >= 1.100.0** (launcher `gpui 0.3.0` needs APIs stabilised in 1.100).
Only Debian experimental currently has a suitable compiler, so this `.deb` is a
CI-built binary package using a pinned Rust toolchain. Once rustc and matching
cargo >= 1.100 enter the target archive, the shared FHS staging and dependency
list here can be moved under `debian/rules`.
