# <img src="branding/afterglow-sigil.svg" alt="" width="40" align="top"> Afterglow

A native PC port of *The Duskbloods*, made by static recompilation. The game's AArch64 code is lifted to C, compiled for x86-64 and run on top of a high-level emulation (HLE) of the Switch 2 OS, with NVN2 graphics translated to Vulkan.

Linux comes first; an experimental Windows cross-build (tested under Wine) and an experimental macOS build on Apple silicon are also supported.

**This repository contains no game code or data.** You need your own dump of the game.

## Status

Work in progress. The game boots, reaches the title menu and plays in-game.

Known issues:

- Hatching-like stripes on some walls.
- Menu text shows overlapping ghost letters after the language is changed while the game runs. Text is correct when the game starts in that language.
- The overlay's serif has no CJK, Greek or Cyrillic glyphs: those characters come from the system font, and from a box when the system has none.
- The tutorial cutscene crashes below 20 fps.
- For now performance is limited by the graphics card in heavy scenes: about 32 fps in the chapel on an RX 6600 class card; the target is 60.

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

# 3. Build the game executable (duskbloods_game)
python3 scripts/build.py
```

"Successfully linked" at the end of step 3 means it worked. A failed link prints `*** LINK FAILED ***` and leaves no binary.

Optional build knobs in `scripts/build.py` (both off by default):
- `AFTERGLOW_JOBS_MEMCAP=1`: caps `-j` using `MemAvailable` (~1.8 GB per job) so parallel compiles do not exhaust RAM.
- `AFTERGLOW_OBJCACHE=<dir>`: caches compiled objects by content SHA-1 across work directories.

Both build scripts print a progress line per compiled file, `[ 12/ 85  14% ETA 4m02s]`, weighted by source bytes (the
25 MB chunks move it, a 40 KB host file barely does) and with an ETA from a smoothed compile rate. `--progress-json
PATH` (or `AFTERGLOW_PROGRESS_JSON=PATH`) rewrites the same state to `PATH` after every file, by rename, for a
launcher's progress bar: `{"step": "compile", "done": 12, "total": 85, "percent": 14, "eta_seconds": 242.0,
"elapsed": 189.4, "seeded": 0, "jobs": 12, "target": "/work/duskbloods_game", "finished": false, "failed": false}`.
`build.py` starts its JSON at `"step": "scan"` until the scan ends (argument-parse errors stop before writing JSON),
and a run that exits nonzero (a compile error,
`*** LINK FAILED ***`, or an early stop) leaves its last state with `"failed": true, "finished": false, "exit_code":
<n>`. The step becomes `"link"` (no ETA, still `finished: false`) while the linker runs, and `finished` turns true only
once it succeeded; a tree with nothing to compile still writes `"step": "link"` and ends at `"percent": 100,
"finished": true`. `build.py --check` prints `{"compile": N, "relink": true|false, "gen_changed": true|false}` as its
last stdout line and exits 0 without compiling or linking: `relink` is true when anything would compile, the exe is
missing, an object is newer than it, or `<exe>.build.json` differs from what a link now would write. The scan still
writes the version header and the hooked chunk copies, so pass the same `--work`/`--host` paths (the stamp records
them) and the same `AFTERGLOW_OBJCACHE` setting as the build.

### With Nix

`nix build` builds the renderer and packages it with the lifter and scripts. `nix develop` gives a shell with the whole toolchain for the steps above. The packaged `afterglow` command works on your own dump, so no game code enters the Nix store:

```sh
export WORK_DIR=~/afterglow GAME_DIR=/path/to/dump   # GAME_DIR holds exefs/ and romfs/
nix run . -- lift    # step 1
nix run . -- build   # step 3; step 2 comes prebuilt in the package and is copied next to the game
nix run . -- run
```

### On macOS (Apple silicon)

The same three steps build `afterglow_vk.dylib` and `duskbloods_game` natively with the system clang and linker; Vulkan runs on MoltenVK. Tested on an Apple M4 with macOS 26 (macOS 14.4 or newer is needed).

```sh
brew install molten-vk vulkan-loader vulkan-headers spirv-headers sdl3 ffmpeg opus openssl pkgconf
python3 -m pip install lz4
```

`VMA_DIR` may point at the Vulkan Memory Allocator; without it `gpu/vk/compat/vma_direct` stands in (one allocation per resource). `build.py` defaults to one job per 4 GB of memory. Native 1080p is GPU-bound at about 12 fps on an M4.

### On Windows

The same three steps build a Windows pair, `afterglow_vk.dll` and `duskbloods_game.exe`, when `RX_TARGET=windows` is set. The build is a cross build and runs on the Linux host; only the game itself needs Windows.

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
python3 scripts/build.py         # -> $WORK_DIR/duskbloods_game.exe, icon from branding/afterglow.ico
```

`RX_MINGW_CC` and `RX_MINGW_CXX` override the compiler paths. Without `branding/afterglow.ico` the build logs `Windows icon skipped: ...` and still links the exe.

Ship `afterglow_vk.dll` next to the exe with the eight DLLs the game links: `SDL2`, `avcodec-63`, `avutil-61`, `swscale-10`, `swresample-7`, `libcrypto-4-x64`, `libssl-4-x64`, `libopus-0` (the names the sysroot's `bin/` uses). `vulkan-1.dll` comes from the graphics driver, and no Visual C++ redistributable is needed.

Running is the same as on Linux: with no arguments the exe looks for `image.bin`, `romfs\` and `user\` beside itself, and the overlay (`Insert` or `F1`) writes `config\afterglow_options.ini` inside the game folder. A run started from the exe's icon logs to `logs\afterglow_log.txt`.

```bat
duskbloods_game.exe D:\dump\sa\image\image.bin --romfs D:\dump\romfs --user D:\saves
duskbloods_game.exe --prepare-shaders
```

## Launcher

`tools/launcher/` is the port's launcher, a Rust program with a GPUI window (`afterglow-launcher`) and a console twin (`ag_launcher`) that prints the same lines. It runs the build steps above from one window: "Convert my game" runs the converter when there is no converted game, "Play" starts it, and Build and Rebuild ask `scripts/build.py --check` what is stale, then runs only what is needed -- `scripts/lift.py`, `scripts/build_vk.py` and `scripts/build.py` -- with their `--progress-json` driving the progress bar. The command line does the same without a window: `ag_launcher --play`, `--convert`, `--simulate` (what a start would do; nothing is written or started), `--collect-logs`, `--build-mod <folder>`, `--botmatch on|off`.

The Settings window edits `config/afterglow_options.ini` the way the overlay does: the known keys in place, every other line (comments, blanks, keys of a later version) as it was, `options_version=6` written on save, and nothing written while the game runs. A start reads the folder layout, the last run's `logs/afterglow_crash.txt` (as a notice), `config/launcher_env.txt`, the Bot Match switch (`user/beta/botmatch.txt`) and the online way, and writes the game's log into `logs/afterglow_log.txt` through the launcher with this PC's details hidden.

Online play is optional: the window's **Online package** row takes the folder of a tester package and keeps the choice in `config/launcher_env.txt` (`--online-package <tester package>` does the same from the command line; `--online-real` allows servers off this PC, owner gate G-real). The values a package supplies are never shown or written. `--test-controller` reads the controllers and keys as the game does, and `--collect-logs` puts the logs into `logs/Duskbloods PC logs.zip` inside the game folder with this PC's details hidden; nothing is uploaded.

### Verify a download

Every release published after manifest signing was added carries `afterglow-manifest.json` with the SHA-256 of each asset and `afterglow-manifest.json.sig`, an Ed25519 signature over the manifest's exact bytes; the launcher refuses an update that lacks either. Older releases published before manifest signing was added, including the old rolling `prerelease`, do not have a `.sig`. To check a download by hand, with the release's files in the current folder:

```sh
TAG=v0.3.7 VER=0.3.7
curl -fsSLO https://git.duskbluds.com/extremelysry/afterglow/releases/download/$TAG/afterglow-manifest.json
curl -fsSLO https://git.duskbluds.com/extremelysry/afterglow/releases/download/$TAG/afterglow-manifest.json.sig
cat > afterglow-pub.pem <<'EOF'
-----BEGIN PUBLIC KEY-----
MCowBQYDK2VwAyEAtsuwu/ohxMNOr0nMDHkyJnXMB/az034a1A020B60pgY=
-----END PUBLIC KEY-----
EOF
openssl base64 -d -in afterglow-manifest.json.sig -out afterglow-manifest.json.sig.bin
openssl pkeyutl -verify -pubin -inkey afterglow-pub.pem -rawin -in afterglow-manifest.json -sigfile afterglow-manifest.json.sig.bin
sha256sum afterglow-$VER-linux-x86_64.AppImage   # or afterglow-$VER-windows-x86_64.zip
grep -A1 "afterglow-$VER-linux-x86_64.AppImage" afterglow-manifest.json
```

`Signature Verified Successfully` means the manifest came from the release key; the `sha256sum` line must match the `sha256` the manifest lists for that file.

### With Nix

`nix build .#afterglow-launcher` packages the launcher, and `packages.default` ships it beside the game, so a plain `nix build` installs `bin/afterglow-launcher` next to `bin/afterglow`. The window links Wayland, X11, Vulkan, fontconfig and freetype at run time, and the packaged wrapper puts them on `LD_LIBRARY_PATH`. It needs Rust 1.100.0 (`gpui` 0.3.0 uses `trim_prefix_suffix` and `drop_guard`, stable since then), which the flake pins with rust-overlay; `nix develop` has the same toolchain and the mingw linker for the Windows target.

### On Windows

`tools/launcher/` is the Windows launcher too: `tools/launcher/build_launcher.cmd` builds it with `cargo` into `%WORK_DIR%\launcher`, staging the window as `Duskbloods PC.exe` with its console twin `ag_launcher.exe` and `Collect my logs.cmd`. It also cross-builds on Linux for `x86_64-pc-windows-gnu`, like the game's own Windows build.

## Running

```sh
$WORK_DIR/duskbloods_game $WORK_DIR/sa/image/image.bin \
  --romfs $GAME_DIR/romfs --user $WORK_DIR/user
```

Set `HOS_AUDIO=0` to run without sound, and `HOS_VSYNC_HZ` (30-240, default 60) to match a high refresh rate display.

Online play needs `HOS_FORCE_ONLINE=1`, a server on `127.0.0.1:18443` and its CA at `pki/ca.der` in the working directory (or `HOS_NPLN_CA=/path/to/ca.der`). All connections stay on loopback, and port 443 maps to 18443.

The game can also reach a front door without the online plugin, on every platform. Set it in the launcher's Settings (**Online**, from **Direct online** down), in the overlay's **Online** tab, or with these lines in `config/afterglow_options.ini` (off by default, and ignored when `EDEN_NX2_PLUGIN` is set). It applies at the next start:

```ini
online=real
online_frontdoor=127.0.0.1:18443
online_ca=/path/to/ca.der
online_console=/path/to/console.txt
online_pass=/path/to/pass.txt
```

`online_console` holds the 32-digit hex console ticket and `online_pass` the beta pass the identity is derived from. `HOS_NPLN_CA`, `HOS_NPLN_CODE`, `HOS_NPLN_SECRET` and `HOS_NSA_ID` win over them. An `online_frontdoor` off this PC is ignored unless `AG_PLUGIN_REAL_NET=1` is set. This covers the front door only: the plugin's peer traffic has no replacement here.

**Check server**, in both places, connects once with the settings shown. It says whether the server can be reached, whether its certificate matches `online_ca`, whether it answers as a Duskbloods front door, and whether it refused the ticket. It does not sign in, so a wrong pass only shows in the game. From a command line, with `""` for a setting that is not set:

```sh
$WORK_DIR/duskbloods_game --check-online 127.0.0.1:18443 /path/to/ca.der /path/to/console.txt /path/to/pass.txt
```

It prints `@@done <message>` and exits 0, or `@@error <message>` and exits 3.

By default when no external online settings are active, the game starts a local loopback responder on `127.0.0.1` so offline boots clear title-screen checks; set `HOS_LOCAL_SERVER=0` (or turn **Built-in offline server** off in the launcher's Settings) to disable it.

The overlay opens with `Insert`, `F1`, or `Select` and `Start` together (`MINUS` and `PLUS` on a Nintendo-layout pad), and closes with `Esc`, `Insert`, `F1`, `Home`, the pad's `B`, or that chord. It sets display, graphics and control options (presets, frame generation, upscaling, mouse camera and more) in `afterglow_options.ini`. Environment variables override some of them:
- `HOS_RENDER_PCT=1..400`: internal render resolution as a percentage of the game's own size (100 default). The Render scale row offers 25-100 in steps of 5 and applies at once. `HOS_RENDER_SCALE=0|1|2` still works (0 = 100%, 1 = 80%, 2 = 67%).
- `HOS_WINDOW_MODE=0|1|2`: window mode (0 = windowed default, 1 = borderless fullscreen, 2 = exclusive fullscreen; `HOS_FULLSCREEN=1` maps to borderless).
- `HOS_WINDOW_SIZE=0|1|2|3`: windowed mode resolution (0 = 1280x720 default, 1 = 1920x1080, 2 = 2560x1440, 3 = 3840x2160; applies on restart).
- `HOS_LIVE_RESIZE=0`: the Window size and Resolution rows then apply on restart; by default they apply while the game runs.
- `HOS_UW_KEEP_RSW=1|2`: with the ultrawide scene on, keep the UI band at the game's own width (=1) or widen only the picture band to the scene width (=2, the UI page stays inside the 16:9 band); `2` by default in either ultrawide mode (an explicit `0` turns it off), `HOS_RENDER_SIZE_W` still wins.
- `RX_VK_PRESENT_MODE=0|1|2`: presentation mode (0 = Auto/mailbox default, 1 = VSync/FIFO, 2 = Uncapped/immediate; `RX_VK_FIFO` and `RX_VK_IMMEDIATE` override). On macOS, MoltenVK has no mailbox and every window is composited, so Auto in a window is immediate (FIFO held a 23 fps game to every third 60 Hz refresh, 20 fps); `RX_VK_PRESENT_WINDOWED_SYNC=1` restores FIFO.
- `RX_VK_UPSCALE=0|1|2`: upscaling filter (0 = off, 1 = Catmull-Rom, 2 = Lanczos).
- `RX_VK_MEMO_STAMP=0`: turns off the bind-memo stamp, which marks a buffer's pool in use on a memo hit so a pool merge cannot free memory the GPU is still reading (on by default).
- `RX_VK_PRECOMPILE=1`: builds the noted shader programs and pipelines before the game starts (off by default; boot takes about a second longer, and the first corridor and save loads no longer stall).
- `RX_VK_EXIT_IDLE=0`: turns off the bounded wait for queued GPU work on window close, which stops submitting first so a mid-frame exit cannot cut the GPU off (on by default).
- `RX_VK_PIPE_SKIP=1`: leaves a draw out of the frame while its pipeline is still building, when its targets already hold the last frame's picture; the draw waits for the pipeline by default, which is what the title press needs (left out, it showed as a black bar over the prompt).
- `HOS_FPS_LIMIT_OPT=0`: hides the FPS limit row, shown by default (Off, 30, 60, 90, 120, 144, 165, 240); the limit paces the game and applies at once, with no environment variable needed.
- `HOS_DISPLAY_MODES=0`: hides the Resolution row and uses the four preset window sizes instead of the display's own modes, which are listed by default; the pick is kept as `display_mode=WxH` in `afterglow_options.ini` and applies on restart.
- `HOS_REVERB_OPT=0`: hides the Reverb row, shown by default; off leaves the audio dry.
- `HOS_INPUT_BACKGROUND=0|1` decides whether the controllers count while another window is in front, overriding the overlay's Controller in background row (`0` off, `1` on, unset follows the row); the keyboard and mouse stay with the window in front either way.
- `HOS_INPUT_SCRIPT="<s>:<buttons>[/<ms held>],..."` adds timed presses: seconds, then `A B X Y L R ZL ZR PLUS MINUS LS RS` and `LEFT RIGHT UP DOWN` (or `LUP LDOWN LLEFT LRIGHT` and `RUP RDOWN RLEFT RRIGHT` for the sticks) joined with `+`, held 200 ms unless given (`50:A,52:A,80:LUP/4000`); `HOS_INPUT_EXCLUSIVE` set to any value keeps the player's devices out until 5 s after the last scripted press.
- `HOS_INPUT_LIVE=<file>` adds presses appended to that file while the game runs, in the script's syntax, timed from when each line is read; a line starting with `!` is a command (`!dump`, `!synclog`, `!shots <ms>`, `!rdoc [frames]`, `!flasharm`).
- `HOS_INPUT_FRAME_CLOCK=1` advances the script's seconds and holds at 60 present frames per second instead of wall time (`0`, empty or unset keeps the wall clock).
- `HOS_INPUT_SCRIPT_BACKGROUND` set to any value lets scripted presses count while the game's window is behind another one (the pads still follow `HOS_INPUT_BACKGROUND`).
- `HOS_MENU_REPEAT_GAP=1`: a held arrow or D-pad in the overlay restarts its repeat after a frame longer than 150 ms, so one tap during a slow frame steps once instead of twice (off by default).
- `HOS_PAD_GLYPHS=0`: the menu's button hints are drawn as the plain ring and letter instead of the game's own prompts, a thin ring around a dark disc with the pad's mark in it. On by default.
- `HOS_PAD_TYPE=0|1|2|3`: which pad's marks those hints use: 0 = Auto (follows the controller), 1 = Xbox / PC, 2 = PlayStation, 3 = Switch. It is the Controls page's Controller type row, which keeps a player's pick in `afterglow_options.ini`.
- `HOS_PAD_KBM=0` (or `kbm_prompts=0` in `afterglow_options.ini`; the variable wins when it is set) turns off the keyboard and mouse prompts, which are on by default: once a bound key or mouse button is pressed, or the captured mouse moves (not with the native mouse camera), the key guide's button prompts show the bound keys and mouse buttons. A pad button, or a stick pushed past half way, switches them back to the pad's marks. The paragraph after `HOS_PAD_ART` below has the details.
- `HOS_PAD_LASTDEV=kbm|pad` pins the device that counts as used last, for tests, so input no longer switches it: `kbm` keeps the key prompts, `pad` keeps the pad's marks (as an Xbox pad). It only matters with `HOS_PAD_KBM` on.
- `HOS_INPUT_KEYS=1` lets `HOS_INPUT_SCRIPT` and `HOS_INPUT_LIVE` press keyboard keys. A `VK<n>` token, with `n` the Windows key code in decimal, joins the button names: `10:VK87/2000` holds W for two seconds, and `12:VK69+A` presses E and A together. The key goes through the player's bindings like a real one.
- `HOS_PAD_KGMAP=<site:from:to;...>` remaps the key guide's icon id, the integer behind `MENU_Icon_%05d`: a matching row remaps every call and logs its first hit, `site` and `from` also take `any` or `*`, up to 32 rows, and the numbers are decimal or `0x` hex; it needs `HOS_PAD_SPLIT` and a value under 512 bytes, and a token that is not `site:from:to` is logged and skipped.
- `HOS_PAD_KGROWS=<site:from:to;...>` overrides a produced key code at a site, up to 16 rows with `;` or `,` between them: a row that matches wins over the built-in tables, and one that does not no longer hides them, so a run can test a row while the measured swaps stay live (`HOS_PAD_SPLIT` is still what turns the built-in tables on); a malformed row is skipped, a value that yields no rows logs `pad_kgnm: KGROWS 0 entries`, and a value of 384 bytes or more is not parsed at all.
- `HOS_PAD_KGON=<file>` (default `kgcode.on` in the game's working directory) gates the key code log on that trigger file: each 0 -> 1 edge clears its dedup table and call count, so one run can isolate gameplay, pause, settings or tutorial.
- `HOS_PAD_SPLIT_LOG=0` quiets the pad split's transition and report lines, which are capped either way.
- `HOS_PAD_ART_START`: the key guide's - and + prompts follow the pad family instead of the shipped Switch marks -- Xbox draws View and Menu, PlayStation Create and Options, and Switch is left as shipped -- inside `HOS_PAD_ART`'s re-wrap, where either `HOS_PAD_ART` or `HOS_PAD_SPLIT` serves the file; unset follows `HOS_PAD_SPLIT`, `0` opts out. `HOS_PAD_FAMILY_WAIT`: ms the Auto family waits for a pad before drawing Xbox (default 1500, `0` off). `HOS_NO_SDL=0` now leaves SDL on (before: any value turned it off).
- `HOS_LIVE_HANDHELD=1`: the Handheld profile row applies while the game runs, instead of on restart (off by default).
- `HOS_HANDHELD_OPT=1`: shows the Handheld profile row, which is hidden by default: this game renders the same size docked and handheld, so the row changes nothing you see.
- `HOS_FIX_A62=5`: guards the two NULL dereferences behind the chapel cutscene crash by taking the game's own empty-device and skip paths; off by default, hits logged as `[A62FIX5 hit #n]`.
- `HOS_CUT_DT_CAP_FPS=<fps>`: while a cutscene is playing, raises the engine's frame-delta cap (`+704`, a ceiling in fps: 20 = 50 ms is the engine's default) to the given value, so a slow arm lets the cutscene clock follow real time instead of stretching the scene (75.4 s of content took 103.8 s at 58 ms/frame; the hook brings the act back to 75.5 s): `1` = a 1 s ceiling (the default), `10` = 100 ms, and `20` or more changes nothing; `0` turns the hook off, the saved value goes back the frame the cutscene ends, a mid-scene skip included, and nothing is written outside a cutscene. On by default; `HOS_CUT_DT_CAP_TRACE=1` logs the arm/disarm transitions and every write.
- `HOS_CUT_MOVIE_SYNC=<0|1>`: while a cutscene is playing, clears the movie-act real-delta bypass byte (`+21`) so the movie act uses the engine's smoothed `+612` delta and follows the raised cap; unset or empty follows `HOS_MOVIE_CATCHUP` (on by default), and `0` turns it off.
- `HOS_FIX_C1=1`: returns empty-payload defaults (`0`/`1`) when a refcounted wrapper sees a NULL payload (off by default).
- `HOS_FIX_C8=1`: skips calls on two worker paths when a child pointer is NULL (off by default).
- `RX_VK_LIVE_ROBUST=0`: the Robust buffers row then applies on restart; by default it applies without one, on a device with `VK_EXT_pipeline_robustness` and robust buffer access 2 (a device without them keeps the restart either way).
- `HOS_UW_MODE1=1`: the third Ultrawide mode. Re-wraps the in-game HUD (`menugf/01_000_fe_worlditem`), the tutorial modal
  (`menugf/02_130_tutorial_modal`), the two-line tutorial toast (`menugf/02_131_tutorial_toast`, both modes), the log front end
  (`menugf/01_002_logfe`, mode 1 only) and the talk caption (`menugf/01_061_talk`, mode 1 only) so their elements keep the 16:9
  anchoring on the wider canvas; inert at 1920. A pick of Wide UI turns it on by itself (on by default in mode 1; an explicit `0` in the environment puts a pick of 1 back on 16:9 UI).
- `HOS_UW_HUD=1`: widens only the in-game HUD canvas (slot `0xca1c6cf8`) and leaves the rest of the UI alone; either wide mode fills it in as `1` unless the environment sets it. In mode 2 that canvas holds the HUD in the centred 16:9 band and no other canvas is widened, and an explicit `0` keeps the HUD canvas at 1920; in mode 1 the canvas widen covers the five documents mode 1 re-wraps — the HUD (`0xca1c6cf8`), the tutorial toast (`0x61bb75e3`), the tutorial modal (`0x77b88e8c`), the item log (`0x835d8b46`) and the talk caption (`0xe710a522`) — and an explicit `0` lifts the slot test and widens every 1920x1080 UI canvas.
- `HOS_UW_MARKER_FIX=1`: with a wide picture, rewrites the ten `style.leftVW = left` statements of the HUD document, plus the
  BiteMarker pair, so a marker a script positions itself lands at `50 + (left - 50) * 1920 / picture_w` on the stretched canvas
  instead of the authored 1920 width; either wide mode fills it in as `1` unless the environment sets it, an explicit `0` serves
  the scripts as shipped, and it is inert at 1920. It covers the markers the scripts place themselves; world-projected HUD sprites go through
  `HOS_UW_CENTRE`, below.
- `HOS_UW_CENTRE=1`: with a wide picture, scales the X row (`m[0]`, `m[4]`, `m[8]` and `m[12]`) of the HUD sprite
  projection's `+1040` matrix block at `0x81242e20` by `1920 / picture_w`, so world-projected HUD sprites — verified on the
  world-item ground ring — follow the widened scene instead of staying on 16:9; only that row is scaled, so an icon's size,
  aspect and y are untouched, and the view's matrix is restored after the call. It acts only while `picture_w` is over 1920 and
  only on a 16:9 projection (the matrix's own `r1sq/r0sq` inside 2.25..3.80): at 1920 and below nothing is written, and a
  non-16:9 view is left alone. Either wide mode fills it in as `1` unless the environment sets it, and an explicit `0` reverts
  to the authored position. `HOS_UW_CENTRE_LOG=1` logs the first entry and then the state once a second.

The Ultrawide row (`ultrawide=` in `afterglow_options.ini`) has three modes, all reachable with the arrows and named in the row: 0 "Off (16:9)", 1 "Wide UI" the monitor's shape with the in-game HUD re-anchored for the wide canvas (inert at 1920), and 2 "16:9 UI" the monitor's shape with a centred 16:9 HUD and menus. Until a mode is picked the row reads Auto: on a monitor 2:1 or wider (the primary display's desktop size, so a 16:9 window on a 21:9 desktop counts too) the port starts in 16:9 UI, and a 16:9, 16:10 or 1.9 screen stays off (an Auto row writes no `ultrawide=` line). An explicit 0, 1 or 2 wins, and either wide mode fills in the knobs it needs: `HOS_UW_MODE1` for mode 1, then `HOS_UW_HUD=1`, `HOS_UW_KEEP_RSW=2`, `RX_VK_UI_EDGE_FILL=2`, `HOS_UW_MARKER_FIX=1`, `HOS_UW_CENTRE=1`, `RX_VK_MOVIE_BOX=1` and `HOS_MOVIE_PILLARBOX=1` for both, each only when the environment does not set it, `0` included. A stored 1 written before the row offered it (`options_version` below 4) still reads as 2; a pick of 1 is saved and read back as 1; and a stored 0 from a file older than `options_version=5` is read as Auto once, because those saves wrote `ultrawide=0` whether or not the row was touched. It applies on restart.
Environment overrides: `HOS_ULTRAWIDE=0|1|2` overrides `ultrawide=` (`1` runs as 1: its knob is filled in unless set), while `HOS_PICTURE_W=<w>`, `HOS_RENDER_SIZE_W=<w>`, and `HOS_UI_CANVAS_W=<w>` override the 1080p-based target width, renderer band width (wins over `HOS_UW_KEEP_RSW`), and UI layout canvas width (`64..8192`, off unless set). Every knob an ultrawide mode sets can be turned off again with an explicit `0`; `HOS_UW_MODE1=<0|1>` is the mode-1 HUD re-anchor and `HOS_UW_HUD=1` widens only the in-game HUD canvas (slot `0xca1c6cf8`) while leaving every other UI element where it was.

What the re-wrap leaves alone: menu pages stay in the centred 16:9 band (`HOS_UW_KEEP_RSW=2`), in mode 2 only the HUD canvas is widened (`HOS_UW_HUD=1` widens slot `0xca1c6cf8` and nothing else) while mode 1 widens the five documents it re-wraps, and those five documents are the whole table. Any other document is served as shipped, so on a widened canvas its elements keep the authored 1920 positions (for instance the dim dialogs `02_011`, `01_021`, `01_004`, `04_504`, and `01_003_surveystatus`). The toast has a sheet per mode: mode 1's (`UW_CSS_TOAST`) sets the dialog and its text box to auto width, keeping the
text's `24.074vh` inset from the dialog edge and capping the text at `80vh`, so the toast uses the wider canvas where mode 2
slides it; mode 2's (`UW_CSS_TOAST_M2`) is expressed against the band: it slides the dialog in by the band track plus a
`1.852vh` inset that clears the band's edge fill, so forcing 16:9 UI (`HOS_ULTRAWIDE=2`) on a screen that is already 16:9
pulls the tutorial toast in by `1.852vh` (the track is zero there); Auto never picks mode 2 there. `HOS_UI_CANVAS_W` is the lever that widens every UI canvas instead, and it moves layout caches with it (subtitles 332 px left), which is why mode 1 limits itself to the HUD slot.

`HOS_TEXPOOL_EXTRA_MB=<n>`, off unless set, grows the texture pool by n MiB so the texture allocations a wide render size
runs out of stop being refused (they show as white textures): 400 is the tested value, at about 1 GB more VRAM
and about 2% off the frame rate (44.4 against 43.6 fps, three paired 200 s corridor runs).
`HOS_GFPOOL_EXTRA_MB=<n>` grows the Gameface pool the same way: 8 is the tested value (one 200 s run, 3440x1440 mode 1).
Both knobs grow into the same 592 MiB tail behind the last pool, and are refused together when their sum is over it; when the 2 GiB texture pool nears exhaustion (< 32 MiB spare or overrun), the log warns and points to `HOS_TEXPOOL_EXTRA_MB=400`.

`HOS_MOVIE_PILLARBOX=1` pillarboxes the game's pre-rendered movies on a screen wider than 16:9: a movie frame goes in a centred 16:9 rectangle, the scene keeps the whole width. The renderer knows a movie by the game's steady reads of a `romfs:/movie/` file (a read within the last 750 ms, cleared when the file closes), so no decoder is needed. Off by default; on in either ultrawide mode unless the environment sets it to `0`.

`HOS_MOVIE_CATCHUP=<0..64>` lets pre-rendered `.bk2` movies catch up to wall-clock time: while the film is behind by at least one frame, the movie's own decode loop may skip up to 32 frames per present (default `1`, time-based, so a present rate down to two per second still keeps the film in real time). Because Bink's own drop query returns `0` when a `.bk2` lacks an embedded Bink sound track, slow frames otherwise let video drift behind audio. `0` disables catch-up; `2` or more sets an explicit maximum skip count per present (at most 64). `HOS_MOVIE_PROBE=1` logs per-present movie decode timings and drift without changing behaviour.

`RX_VK_MOVIE_BOX=1` puts the film's own draw in the middle 16:9 of a screen wider than 16:9 instead of letting it stretch across the whole picture: the film keeps its aspect and the sides stay black (the present then takes the picture as it comes, so `HOS_MOVIE_PILLARBOX=1` no longer applies while the film is boxed). Off unless set; on in either ultrawide mode unless the environment sets it to `0`.

`RX_VK_UI_EDGE_FILL=1` gives the UI composite quad the whole target and stretches its u, so the two strips beside the middle 16:9 repeat the layer's edge column through a clamped sampler: a menu's dim then covers the full width, while the corridor and the film keep their edges (measured within 0.5 of 255). Off unless set; `2` is what an ultrawide mode sets by default (the `2` paragraph below).

`RX_VK_UI_EDGE_FILL=2` widens only while a 3D scene is up: the per-present draw count tells a scene (about 500 draws) from the title menu (about 43) and its film, and either state must hold for 30 presents before the widen flips, so a load screen's spike is not counted. Over a scene the strips repeat a page's dim; the title menu stays boxed, where the widened quad would repeat the opaque backdrop's edge column instead. Each flip logs `vk: ui edge <key>: scene up, widening` or `vk: ui edge <key>: no scene, held back` with that present's draw count. `2` is the default in either ultrawide mode; an explicit `0` or `1` in the environment wins.

`HOS_GPARAM_FX=0` disables the effect overrides, which are on by default: the knob only turns the feature on, and the four `afterglow_options.ini` keys decide what is forced, each `1` by default for the game's own value and `0` to turn that effect off (`fx_vignette`, `fx_ca`, `fx_dof`, `fx_motion_blur`). With every key at `1` nothing is forced and no cache is written. At startup the host decodes the drawparam gparams, forces the keyed fields to 0 and serves the re-wrapped files from `<user>/gparam_fx`, so the game data itself is never modified. The cache is rebuilt only when a key or a source file changes. With the knob on (the default), the overlay's Graphics page (`F1`) carries a row for each of the four keys, and the pick is read at the next boot, when the cache is built.

`HOS_FS_OVERLAY=<dir>` overrides read-only `romfs` opens with matching relative files found under `<dir>` (off by default).

`RX_VK_SSBO_PAIR_BARE=0` turns off the fix for one-frame flashes of the scene over the HUD (on by default): storage buffer pointers packed 8 bytes apart are bound up to the end of their pool instead of reading the next word as a size.

`RX_VK_SSBO_STRETCH=0` turns off the fix for single-frame scene brightness swings (on by default): a read-only storage buffer whose size word is short is bound to the end of its pool, up to 64 MB, so the reads past the size word see their data instead of zero.

`HOS_PAD_ART=1` keeps only the picture's geometry -- the four discs' centres and radii, and which letter goes to which: on the first open of `menugf/low/11_ui0.tpf.dcx` the host decodes those sprites' blocks, clears each destination disc's letter box, pastes the letter that belongs there, re-encodes the blocks whose pixels moved, writes the re-wrapped file under `<user>/pad_art` and serves that in its place. The game data itself is never modified, and a file these discs were not measured on (a different length or DCS size) is left as shipped. The shoulder labels' upright L and R read LB and RB the same way: the B is the face badge's own B, box-filtered down to the labels' size and painted on the band. The tilted ZL and ZR are left as shipped unless `HOS_PAD_ART_TRIG=1`, and the second pad picture (`MENU_UI0_Pad02`) is untouched. `HOS_PAD_SPLIT=1` is the single switch for both halves: with it set the picture and the tilted triggers come on together, and a `HOS_PAD_ART` or `HOS_PAD_ART_TRIG` that is set still decides its own half.

`HOS_PAD_KBM` (on by default; `HOS_PAD_KBM=0` or `kbm_prompts=0` turns it off) draws the key guide's 33 prompt cells (`SB_UI0_KG_0`, in the same file) a second time, as keycaps and mouse glyphs, when the game first opens `menugf/low/11_ui0.tpf.dcx`. Each cell shows the key bound to the button it stands for, taken from the `key_<button>=` lines (the first key, or the second when the first is empty). The face buttons, shoulders, Plus and Minus get one keycap each. The D-pad and left stick cells show the d-pad keys and the `key_move_*` keys: one key, a pair, or four in a cross. The right stick's direction cells show the `key_cam_*` keys, and the right stick itself shows a mouse with four arrows, since the mouse turns the camera. Left, right and middle are drawn as a mouse with that button marked; the side buttons as M4/M5 keys. A button with no key, or a key with no glyph, keeps the pad's own mark for its whole cell (a pair or cross needs every key). At the first present after the last-used device changes, the host rewrites the key guide atlas in place with the matching cells and the renderer re-uploads it. Pages and hints laid out after the switch show the new set, and rebinding a key on the Controls page redraws the cells that show it.
Prompts already on screen at the switch refresh with it: after the swap the host asks the UI to repaint its views.
The glyphs are drawn in code (no font file) in the shipped prompts' colours, and the game data itself is never modified. It works with or without `HOS_PAD_ART`: with it the pad cells are the repainted ones, without it the shipped ones.

## Contributing

Help is welcome and really appreciated, whether it's code, testing or bug reports.

Most needed:

- **Windows testing.** The Windows cross-build runs under Wine; testing and bug reports on real Windows hardware are welcome.
- **Testing on hardware we lack**: NVIDIA GPUs on Linux, NVIDIA and AMD GPUs on Windows, and Intel CPUs and GPUs on both. Reports with your CPU, GPU, driver version and a log help a lot.

Coding agents should read `AGENTS.md` first.

## Legal

You must own the game and dump it yourself. Do not open issues or pull requests that contain game files, keys or generated C. `scripts/check_content.sh` checks the tree for them.

Licensed under GPL-3.0-or-later; see `LICENSE`. Third-party code and its licenses are listed in `THIRD_PARTY_NOTICES.md`.
Release downloads include a plain-text `SOURCE` file (the Windows zip's root and `usr/share/licenses/afterglow/SOURCE` in the AppImage) naming the exact commit and release tag of the build and linking to the repository archive `.tar.gz` and `.zip` for that commit. The source archive is not bundled inside the release.
The overlay's serif face is EB Garamond, embedded in the renderer under the SIL Open Font License 1.1 (see `THIRD_PARTY_NOTICES.md`).

*The Duskbloods* is a trademark of its owners. This project is not affiliated with or endorsed by them.
