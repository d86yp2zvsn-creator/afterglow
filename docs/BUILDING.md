# Building Afterglow from source

This page is for developers and for platforms without a release download (macOS). Players should start with the [README](../README.md). Coding agents read [`AGENTS.md`](../AGENTS.md) too.

## How it works

| Part | Where | What it does |
|------|-------|--------------|
| Lifter | `lifter/`, `third_party/a64-kit/` | Turns the game's executables into C |
| Host runtime | `host/` | HLE of the Switch 2 OS services: memory, threads, filesystem, audio, input, network |
| Renderer | `gpu/vk/` | NVN2 to Vulkan, with Eden's shader recompiler for Maxwell/Ampere shaders to SPIR-V |
| Build scripts | `scripts/` | Lifting, compiling and linking |
| Launcher | `tools/launcher/` | The Rust launcher: converts and builds the game, starts it, edits the options, collects the logs |

## Requirements

- Linux on x86-64 with FMA3 (Intel Haswell or AMD Piledriver and newer; build with `A64_FPX_FMA3=0` otherwise). The default build also targets x86-64-v3 (AVX2: Intel Haswell or AMD Excavator and newer); pass `--chunk-opt O1` to `scripts/build.py` on older CPUs
- A Vulkan driver with `VK_EXT_mesh_shader` and `VK_EXT_external_memory_host`
- clang, lld, pkg-config, and Python 3 with the `lz4` package; SDL3 (SDL2 works, without the window icon), FFmpeg, Opus and OpenSSL for the game; `rsvg-convert` or ImageMagick to render the window icon
- Without Nix, the Vulkan headers, SPIR-V headers, Vulkan Memory Allocator and the Vulkan loader for the renderer: set `VULKAN_HEADERS_DIR`, `SPIRV_HEADERS_DIR`, `VMA_DIR` and `VULKAN_LOADER_DIR` to their prefixes (`/usr` for system packages) before `scripts/build_vk.py`
- Your own dump of the game: `exefs` and `romfs`

## Building

Paths come from `scripts/.env`. Copy `scripts/.env.example` to `scripts/.env` and set `WORK_DIR` and `GAME_DIR` (with `exefs/` and `romfs/` inside). Unset keys fall back to `work/` and `game/` inside the repo, and every script flag (`--work`, `--exefs`, ...) still overrides them.

```sh
# 1. Lift the game's executables to C (reads GAME_DIR/exefs)
python3 scripts/lift.py

# 2. Build the Vulkan renderer (afterglow_vk.so)
python3 scripts/build_vk.py

# 3. Build the game executable (afterglow)
python3 scripts/build.py
```

"Successfully linked" at the end of step 3 means it worked. A failed link prints `*** LINK FAILED ***` and leaves no binary.

Optional build knobs in `scripts/build.py` (both off by default):
- `AFTERGLOW_JOBS_MEMCAP=1`: caps `-j` using `MemAvailable` (~1.8 GB per job) so parallel compiles do not exhaust RAM.
- `AFTERGLOW_OBJCACHE=<dir>`: caches compiled objects by content SHA-1 across work directories. Host objects are
  keyed by content even without it, so a host file with an old mtime (packages, the AppImage) still rebuilds. The key
  hashes every non-system header the compile reads (`clang -MM`, so `../gpu/vk/vk_api.h` too), and a header the
  object's depfile lists that is newer than the object also rebuilds it. The cache keeps each object's depfile.

Both build scripts print a progress line per compiled file, `[ 12/ 85  14% ETA 4m02s]`, weighted by source bytes (the
25 MB chunks move it, a 40 KB host file barely does) and with an ETA from a smoothed compile rate. `--progress-json
PATH` (or `AFTERGLOW_PROGRESS_JSON=PATH`) rewrites the same state to `PATH` after every file, by rename, for a
launcher's progress bar: `{"step": "compile", "done": 12, "total": 85, "percent": 14, "eta_seconds": 242.0,
"elapsed": 189.4, "seeded": 0, "jobs": 12, "target": "/work/afterglow", "finished": false, "failed": false}`.
`build.py` starts its JSON at `"step": "scan"` until the scan ends (argument-parse errors stop before writing JSON),
and a run that exits nonzero (a compile error,
`*** LINK FAILED ***`, or an early stop) leaves its last state with `"failed": true, "finished": false, "exit_code":
<n>`. The step becomes `"link"` (no ETA, still `finished: false`) while the linker runs, and `finished` turns true only
once it succeeded; a tree with nothing to compile still writes `"step": "link"` and ends at `"percent": 100,
"finished": true`. `build.py --check` prints `{"compile": N, "relink": true|false, "gen_changed": true|false, "version_changed":
true|false}` as its last stdout line and exits 0 without compiling or linking: `relink` is true when anything would
compile, the exe is missing, an object is newer than it, or `<exe>.build.json` differs from what a link now would
write. When the host has an HLE for an import the last lift did not hook, it prints `{"compile": 0, "relink": true,
"gen_changed": false, "needs_lift": true}` and exits 1; the launcher then lifts before it builds. The scan still
writes the version header and the hooked chunk copies, so pass the same `--work`/`--host` paths (the stamp records
them) and the same `AFTERGLOW_OBJCACHE` setting as the build.

A build tuned with a profile of your own play is the launcher's Settings, Advanced, Tuning
([how it works](OPTIONS.md#tuning-the-game-for-your-pc)). By hand it is two builds:

```sh
AFTERGLOW_PGO_GEN=1 python3 scripts/build.py      # a game that records; keep this build's afterglow.build.json
# play with LLVM_PROFILE_FILE=$WORK_DIR/pgo/pgo-%p.profraw HOS_PGO_WRITE=30
python3 scripts/pgo_merge.py $WORK_DIR/pgo/tuned.profdata $WORK_DIR/pgo --build-json $WORK_DIR/afterglow.build.json
AFTERGLOW_PGO_USE=$WORK_DIR/pgo/tuned.profdata python3 scripts/build.py
```

`python3 scripts/pgo_merge.py --check-tools` says whether your clang has the profile runtime this needs. A profile is
made from the game's code, so do not share one or add it to the repo.

### With Nix

`nix build .#afterglow-git` builds the renderer and packages it with the lifter and scripts. `nix develop` gives a shell with the whole toolchain for the steps above. The packaged `afterglow` command works on your own dump, so no game code enters the Nix store:

```sh
export WORK_DIR=~/afterglow GAME_DIR=/path/to/dump   # GAME_DIR holds exefs/ and romfs/
nix run .#afterglow-git -- lift    # step 1
nix run .#afterglow-git -- build   # step 3; step 2 comes prebuilt in the package and is copied next to the game
nix run .#afterglow-git -- run
```

### On macOS (Apple silicon)

The same three steps build `afterglow_vk.dylib` and `afterglow` natively with the system clang and linker; Vulkan runs on MoltenVK. Tested on an Apple M4 with macOS 26 (macOS 14.4 or newer is needed).

```sh
brew install molten-vk vulkan-loader vulkan-headers spirv-headers sdl3 ffmpeg opus openssl pkgconf
python3 -m pip install lz4
```

`VMA_DIR` may point at the Vulkan Memory Allocator; without it `gpu/vk/compat/vma_direct` stands in (one allocation per resource). `build.py` defaults to one job per 4 GB of memory. Native 1080p is GPU-bound at about 12 fps on an M4.

### On Windows

The same three steps build a Windows pair, `afterglow_vk.dll` and `afterglow.exe`, when `RX_TARGET=windows` is set. The build is a cross build and runs on the Linux host; only the game itself needs Windows.

- LLVM-MinGW with UCRT and posix threads, e.g. `llvm-mingw-20261117-ucrt` (the release this port was built and run with), unpacked anywhere. The target is `x86_64-w64-mingw32`
- A Windows sysroot: `include/` with the SDL2, FFmpeg, Opus and OpenSSL headers and `bin/` with their DLLs and import libraries
- `python3` with `lz4`, and the same Vulkan/SPIR-V headers the Linux build uses (see With Nix)
- Your own dump (see Requirements)

```sh
export RX_TARGET=windows
export AFTERGLOW_MINGW=/path/to/llvm-mingw     # has bin/x86_64-w64-mingw32-clang and -clang++
export RX_WIN_SYSROOT=/path/to/win-sysroot     # include/ and bin/ with the DLLs named below

python3 scripts/lift.py          # step 1, unchanged
python3 scripts/build_vk.py      # -> $WORK_DIR/afterglow_vk.dll
python3 scripts/build.py         # -> $WORK_DIR/afterglow.exe, icon from branding/afterglow.ico
```

`RX_MINGW_CC` and `RX_MINGW_CXX` override the compiler paths. Without `branding/afterglow.ico` the build logs `Windows icon skipped: ...` and still links the exe.

Ship `afterglow_vk.dll` next to the exe with the eight DLLs the game links: `SDL2`, `avcodec-63`, `avutil-61`, `swscale-10`, `swresample-7`, `libcrypto-4-x64`, `libssl-4-x64`, `libopus-0` (the names the sysroot's `bin/` uses). `vulkan-1.dll` comes from the graphics driver, and no Visual C++ redistributable is needed.

Running is the same as on Linux: with no arguments the exe looks for `image.bin`, `romfs\` and `user\` beside itself, and the overlay (`Insert` or `F1`) writes `config\afterglow_options.ini` inside the game folder. A run started from the exe's icon logs to `logs\afterglow_log.txt`.

```bat
afterglow.exe D:\dump\sa\image\image.bin --romfs D:\dump\romfs --user D:\saves
afterglow.exe --prepare-shaders --romfs D:\dump\romfs
```

## Launcher

`tools/launcher/` is the port's launcher, a Rust program that opens a GPUI window, or runs its command line when given CLI flags. It runs the build steps above from one window: "Convert my game" runs the converter when there is no converted game or the launcher update changed its host or lift (the "done" record keeps the bundle's `host_sig` and the march), "Play" starts it, and Build and Rebuild ask `scripts/build.py --check` what is stale, then runs only what is needed -- `scripts/lift.py`, `scripts/build_vk.py` and `scripts/build.py` -- with their `--progress-json` driving the progress bar. The command line does the same without a window: `afterglow --play`, `--convert`, `--simulate` (what a start would do; nothing is written or started), `--collect-logs`, `--build-mod <folder>`, `--botmatch on|off`.

A release that changes no host code does not ask for a new convert, so the converted game keeps the previous `AFTERGLOW_VERSION` in its logs and crash reports: `host_sig` leaves the version header out on purpose.

Once the converted game is ready, **Prepare shaders** runs the game's `--prepare-shaders` (`@@stage`, `@@progress`, `@@done shaders` and `@@error` lines on its output): the same progress bar shows its stage and progress, with Cancel. Beside the button the window says `Not preloaded`, `Ready` or `Needs update` (another game version, renderer, GPU driver or shader setting, or a run that was stopped), and it offers the step after a conversion; Play works without it. See [Preparing shaders](OPTIONS.md#preparing-shaders). `RX_VK_PRECOMPILE=1` in Settings > Advanced stays the per-start option (docs/OPTIONS.md).

The Settings window edits `config/afterglow_options.ini` the way the overlay does: the known keys in place, every other line (comments, blanks, keys of a later version) as it was, `options_version=6` written on save, and nothing written while the game runs (the game holds `config/afterglow.lock` in its folder for as long as it runs, and the launcher counts a game as running only while that lock is held; under AG_GAME_LIB=1 the game finds its folder from the game library's own path, so the lock, `config/` and `logs/` are in the game folder there too). A second start on a folder whose lock is held refuses: Play and `--play` report "Afterglow is already running from this game folder", and the game itself (also `--prepare-shaders`) exits with code 4 before it rotates the log. A start reads the folder layout, the last run's `logs/afterglow_crash.txt` (as a notice), `config/launcher_env.txt`, the Bot Match switch (`user/beta/botmatch.txt`) and the online way, and writes the game's log into `logs/afterglow_log.txt` through the launcher with this PC's details hidden.

Online play is optional: the window's **Online package** row takes the folder of a tester package and keeps the choice in `config/launcher_env.txt` (`--online-package <tester package>` does the same from the command line; `--online-real` allows servers off this PC, owner gate G-real). The values a package supplies are never shown or written. `--test-controller` reads the controllers and keys as the game does, and `--collect-logs` puts the logs into `logs/afterglow-logs.zip` inside the game folder with this PC's details hidden; nothing is uploaded.


### With Nix

`nix build .#afterglow-git` builds the renderer and packages the single Rust binary as `bin/afterglow`, with the runtime sources under `share/afterglow` and the renderer at `lib/afterglow/afterglow_vk.so`. The binary links Wayland, X11, Vulkan, fontconfig and freetype at run time, and the packaged wrapper puts them on `LD_LIBRARY_PATH`. It needs Rust 1.100.0 (`gpui` 0.3.0 uses `trim_prefix_suffix` and `drop_guard`, stable since then), which the flake pins with rust-overlay; `nix develop` has the same toolchain and the mingw linker for the Windows target.

`afterglow-prerelease` wraps the newest published pre-release AppImage pinned in `packaging/nix/release-pin.json` (the AppImage carries its own toolchain); `afterglow-stable` wraps the pinned stable release and exists once the pin has a `stable` entry. `afterglow` (also `packages.default`) is `afterglow-stable` when one is pinned, else `afterglow-prerelease`.

Existing `nix profile install .#afterglow` users move from the source build to the AppImage wrapper on `nix profile upgrade afterglow`; install `.#afterglow-git` to keep the source build. All variants share the program name `afterglow`, so two cannot be installed side by side in one `nix profile`. The release page keeps the newest 10 prereleases and never deletes the tag pinned in `packaging/nix/release-pin.json`. The release workflow updates the pin after each publish. To refresh it by hand (recovery, forks), run `python3 scripts/ci/update_nix_pin.py --channel prerelease`. Only the current pin is protected: an older `flake.lock` that still pins a bumped-past prerelease gets a 404 once that release falls out of the newest 10, and `nix flake update` moves it to the current pin.

A launcher running from the store never checks the release feed: the window says updates are managed by Nix, Settings hides the update rows, and `--check-update` prints that and exits 2.

### On Windows

`tools/launcher/` is the Windows launcher too: `tools/launcher/build_launcher.cmd` builds it with `cargo` into `%WORK_DIR%\launcher`, staging `afterglow.exe` (one binary for the window and the command line). It also cross-builds on Linux for `x86_64-pc-windows-gnu`, like the game's own Windows build.
