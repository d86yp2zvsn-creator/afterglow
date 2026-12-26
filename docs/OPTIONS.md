# Command line, online and environment options

Everything here is optional. The launcher and the in-game overlay cover normal play; see the [README](../README.md).

## Running

```sh
$WORK_DIR/afterglow $WORK_DIR/sa/image/image.bin \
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
$WORK_DIR/afterglow --check-online 127.0.0.1:18443 /path/to/ca.der /path/to/console.txt /path/to/pass.txt
```

It prints `@@done <message>` and exits 0, or `@@error <message>` and exits 3.

By default when no external online settings are active, the game starts a local loopback responder on `127.0.0.1` so offline boots clear title-screen checks; set `HOS_LOCAL_SERVER=0` (or turn **Built-in offline server** off in the launcher's Settings) to disable it.

The overlay opens with `Insert`, `F1`, or `Select` and `Start` together (`MINUS` and `PLUS` on a Nintendo-layout pad), and closes with `Esc`, `Insert`, `F1`, `Home`, the pad's `B`, or that chord. It sets display, graphics and control options (presets, frame generation, upscaling, mouse camera and more) in `afterglow_options.ini`. Environment variables override some of them:
- `HOS_RENDER_PCT=1..400`: internal render resolution as a percentage of the game's own size (100 default). The Render scale row offers 25-100 in steps of 5 and applies at once. `HOS_RENDER_SCALE=0|1|2` still works (0 = 100%, 1 = 80%, 2 = 67%).
- `HOS_WINDOW_MODE=0|1|2`: window mode (0 = windowed default, 1 = borderless fullscreen, 2 = exclusive fullscreen; `HOS_FULLSCREEN=1` maps to borderless).
- `HOS_WINDOW_SIZE=0|1|2|3`: windowed mode resolution (0 = 1280x720 default, 1 = 1920x1080, 2 = 2560x1440, 3 = 3840x2160; applies on restart).
- `display_backend=0|1|2` / `--display-backend auto|wayland|x11`: on Linux, the game's display driver (0 = Auto follows the desktop, 1 = Wayland, 2 = X11). Wayland sets `SDL_VIDEODRIVER` and `SDL_VIDEO_DRIVER` to `wayland`; X11 sets both to `x11` and runs through XWayland under a Wayland desktop; Auto leaves them alone. `--display-backend` overrides the Graphics row's saved value, and a change applies on restart.
- `HOS_DISPLAY_FALLBACK=1` (Linux, off by default): when a forced driver (`SDL_VIDEODRIVER`/`SDL_VIDEO_DRIVER`, as `display_backend` sets) cannot start or cannot make the window, for example Wayland in an X11 session, the game tries once more with its default list minus the forced driver(s): `wayland,x11` without the forced names, or SDL's own order under gamescope or when nothing is left. The log shows `display: <driver> failed: <step>: ...; falling back to <list>` (`SDL's own order` when the list is empty) and `display: opened <driver>`. If that fails too, the game prints `display: no video driver could open a window` and exits with code 1. Without a forced driver, or with no SDL library at all, the game runs on without a window as before.
- `HOS_LIVE_RESIZE=0`: the Window size and Resolution rows then apply on restart; by default they apply while the game runs.
- `HOS_UW_KEEP_RSW=1|2`: with the ultrawide scene on, keep the UI band at the game's own width (=1) or widen only the picture band to the scene width (=2, the UI page stays inside the 16:9 band); `2` by default in either ultrawide mode (an explicit `0` turns it off), `HOS_RENDER_SIZE_W` still wins.
- `RX_VK_PRESENT_MODE=0|1|2`: presentation mode (0 = Auto/mailbox default, 1 = VSync/FIFO, 2 = Uncapped/immediate; `RX_VK_FIFO` and `RX_VK_IMMEDIATE` override). On macOS, MoltenVK has no mailbox and every window is composited, so Auto in a window is immediate (FIFO held a 23 fps game to every third 60 Hz refresh, 20 fps); `RX_VK_PRESENT_WINDOWED_SYNC=1` restores FIFO.
- `RX_VK_UPSCALE=0|1|2`: upscaling filter (0 = off, 1 = Catmull-Rom, 2 = Lanczos).
- `RX_VK_MEMO_STAMP=0`: turns off the bind-memo stamp, which marks a buffer's pool in use on a memo hit so a pool merge cannot free memory the GPU is still reading (on by default).
- `RX_VK_PRECOMPILE=1`: builds the noted shader programs and pipelines before the game starts (off by default; boot takes about a second longer, and the first corridor and save loads no longer stall).
- `RX_VK_EXIT_IDLE=0`: turns off the bounded wait for queued GPU work on window close, which stops submitting first so a mid-frame exit cannot cut the GPU off (on by default).
- `RX_VK_LOOKAHEAD=1`: at the first wait for a pipeline that is not built yet, the rest of that submission's pipelines are queued too and built side by side; the same picture with shorter first-time stalls (off by default; an online start turns it on, `RX_VK_LOOKAHEAD=0` in `launcher_env.txt` keeps it off).
- `RX_VK_PIPE_SKIP=0`: always waits for a draw's pipeline while it builds. By default such a draw is left out of the frame when any of its targets holds an earlier frame's picture and any of them was rendered in the last two presents; it stays out at every present until the pipeline is ready, while the rule holds.
- `RX_VK_PIPE_SKIP_RECENT=<n>`: how many presents back a target still counts as just rendered for that rule (2 by default). A draw whose targets were all idle for more than n presents waits for its pipeline instead: left out, the glyph page the game resets on a language switch kept the old language's letters around the new text. A draw in the first n presents after an idle stretch, such as the second frame of a burst, can still be left out. `=0` turns the window off and leaves out every such draw, as before.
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
- `menu_ab_swap=1|0` (A/B swap in menus, on by default): menus swap only Confirm (A) and Cancel (B) (bottom confirms, right cancels); X, Y, and all gameplay buttons stay in Switch positions, and button prompts switch to Xbox style (with `controller_type=3` Switch, `-`/`+` stay Switch; with `controller_type=2` PlayStation, `-`/`+` draw `Create`/`Options`). `0` uses Nintendo positions and shipped Switch art everywhere. `key_a..key_y` stay editable in the overlay and the launcher; `pad_a..pad_y` are no longer written, and stale lines are ignored and dropped on save. Applies after a restart. `HOS_PAD_SPLIT=1|0` in the environment overrides it (an empty value does not).
- `HOS_PAD_KBM=0` (or `kbm_prompts=0` in `afterglow_options.ini`; the variable wins when it is set) turns off the keyboard and mouse prompts, which are on by default: once a bound key or mouse button is pressed, or the captured mouse moves (not with the native mouse camera), the key guide's button prompts show the bound keys and mouse buttons. A pad button, or a stick pushed past half way, switches them back to the pad's marks. The paragraph after `HOS_PAD_ART` below has the details.
- `HOS_PAD_LASTDEV=kbm|pad` pins the device that counts as used last, for tests, so input no longer switches it: `kbm` keeps the key prompts, `pad` keeps the pad's marks (as an Xbox pad). It only matters with `HOS_PAD_KBM` on.
- `HOS_SWKBD=1` (off by default): on `nn::swkbd::ShowKeyboard` calls, opens an on-screen keyboard overlay; requires matching `afterglow` and `afterglow_vk.so` builds (`AGVK_API_VERSION` 19). The last-used device picks its form, as it does for the button prompts. A controller gets a 6x7 grid (`A-Z`, `0-9`, `SPACE`, `BACK`, `DONE`, `CANCEL`, and `SHIFT` to toggle lowercase letters). Keyboard and mouse (no SDL or XInput controller, `HOS_NO_SDL=1` with no XInput pad, or keyboard/mouse used last with `kbm_prompts` on) get a text box: type, `Backspace`/`Delete` to erase, `Enter` to confirm, `Esc` to cancel. The first controller press, or a stick pushed past the menu threshold (a drifting stick too), turns the box into the grid. `HOS_SWKBD_TEXT` (default `"Hunter"`) is the fallback when `HOS_SWKBD` is off or 0, or the overlay has not opened within 5 s. The overlay keeps to the game's length limits: typing stops at its maximum, and `DONE`/`START` do nothing below its minimum (an empty name never submits). Keys and buttons held when it closes reach the game only after they are let go. Physical keyboard typing works in both forms. Unplugging the last controller while the grid is up, or losing renderer polling for 15 s, returns cancel (`0x29F`, empty string); a re-prompt after that opens the text box. A grid that never saw a controller the port counts (SDL or XInput) does not cancel on its own; `Esc`, `MINUS` or `CANCEL` close it.
- `HOS_INPUT_KEYS=1` lets `HOS_INPUT_SCRIPT` and `HOS_INPUT_LIVE` press keyboard keys. A `VK<n>` token, with `n` the Windows key code in decimal, joins the button names: `10:VK87/2000` holds W for two seconds, and `12:VK69+A` presses E and A together. The key goes through the player's bindings like a real one.
- `HOS_PAD_KGMAP=<site:from:to;...>` remaps the key guide's icon id, the integer behind `MENU_Icon_%05d`: a matching row remaps every call and logs its first hit, `site` and `from` also take `any` or `*`, up to 32 rows, and the numbers are decimal or `0x` hex; it needs the A/B swap in menus on (`menu_ab_swap=1`, or `HOS_PAD_SPLIT=1`) and a value under 512 bytes, and a token that is not `site:from:to` is logged and skipped.
- `HOS_PAD_KGROWS=<site:from:to;...>` overrides a produced key code at a site, up to 16 rows with `;` or `,` between them: a row that matches wins over the built-in tables, and one that does not no longer hides them, so a run can test a row while the measured swaps stay live (A/B swap in menus -- `menu_ab_swap=1` or `HOS_PAD_SPLIT=1` -- is still what turns the built-in tables on); a malformed row is skipped, a value that yields no rows logs `pad_kgnm: KGROWS 0 entries`, and a value of 384 bytes or more is not parsed at all.
- `HOS_PAD_KGON=<file>` (default `kgcode.on` in the game's working directory) gates the key code log on that trigger file: each 0 -> 1 edge clears its dedup table and call count, so one run can isolate gameplay, pause, settings or tutorial.
- `HOS_PAD_SPLIT_LOG=0` quiets the pad split's transition and report lines, which are capped either way.
- `HOS_PAD_ART_START`: the key guide's - and + prompts follow the pad family instead of the shipped Switch marks -- Xbox draws View and Menu, PlayStation Create and Options, and Switch is left as shipped -- inside `HOS_PAD_ART`'s re-wrap, where either `HOS_PAD_ART` or the A/B swap in menus (`menu_ab_swap=1`, or `HOS_PAD_SPLIT=1`) serves the file; unset follows it, `0` opts out. `HOS_PAD_FAMILY_WAIT`: ms the Auto family waits for a pad before drawing Xbox (default 1500, `0` off). `HOS_NO_SDL=0` now leaves SDL on (before: any value turned it off).
- `HOS_LIVE_HANDHELD=1`: the Handheld profile row applies while the game runs, instead of on restart (off by default).
- `HOS_RENDER_MAX_H=<1082..2160>`: allocates scene and window targets up to that height at boot for live **Render resolution** (`Render scale` / `1920x1080` / `2560x1440` / `3840x2160 (4K)`) switching. Off by default on fresh 1080p installs, and auto-enabled to `2160` when `afterglow_options.ini` has `render_height > 1080` (or via the launcher's Advanced switch); `HOS_RENDER_MAX_H=0` opts out and hides the row.
- `HOS_RENDER_H=<1080..2160>`: overrides `render_height` in `afterglow_options.ini` when `HOS_RENDER_MAX_H` is set (off by default).
- `HOS_GPU_ARENA_EXTRA_MB=<n>`: grows `GFX_GraphicsPrivate` by `n` MiB for render targets above 1080p (off at 1080p; auto-defaults to `512` for `HOS_RENDER_MAX_H` `1082..1440` and `2048` for `> 1440`, committed on first touch; `0` disables; when `HOS_MEMORY_MB` is unset, `hos_total_memory` grows by the same amount; when `HOS_MEMORY_MB` is set lower, the automatic grant clamps to available headroom above 10959 MiB while explicit requests exceeding it are refused and logged).
- `HOS_HANDHELD_OPT=1`: shows the Handheld profile row, which is hidden by default: this game renders the same size docked and handheld, so the row changes nothing you see.
- `HOS_FIX_A62=5`: guards the two NULL dereferences behind the chapel cutscene crash by taking the game's own empty-device and skip paths; off by default, hits logged as `[A62FIX5 hit #n]`.
- `HOS_CUT_DT_CAP_FPS=<fps>`: while a cutscene is playing, raises the engine's frame-delta cap (`+704`, a ceiling in fps: 20 = 50 ms is the engine's default) to the given value, so a slow arm lets the cutscene clock follow real time instead of stretching the scene (75.4 s of content took 103.8 s at 58 ms/frame; the hook brings the act back to 75.5 s): `1` = a 1 s ceiling (the default), `10` = 100 ms, and `20` or more changes nothing; `0` turns the hook off, the saved value goes back the frame the cutscene ends, a mid-scene skip included, and nothing is written outside a cutscene. On by default; `HOS_CUT_DT_CAP_TRACE=1` logs the arm/disarm transitions and every write.
- `HOS_CUT_MOVIE_SYNC=<0|1>`: while a cutscene is playing, clears the movie-act real-delta bypass byte (`+21`) so the movie act uses the engine's smoothed `+612` delta and follows the raised cap; unset or empty follows `HOS_MOVIE_CATCHUP` (on by default), and `0` turns it off.
- `HOS_FIX_C1=1`: returns empty-payload defaults (`0`/`1`) when a refcounted wrapper sees a NULL payload (off by default).
- `HOS_FIX_C8=<0|1>`: skips calls on two worker paths (`f_840f37bc`, `f_84164300`) when a child pointer is NULL (off by default at 1080p; auto-enabled as a safety guard when `HOS_RENDER_MAX_H > 1080`; `0` disables).
- `RX_VK_UI_4K_SCALE=<0|1>`: scales the 1920x1080 UI composite quad and squished overlay cards against the active viewport when rendering above 1080p (on by default, inert at `<= 1080p`; `0` disables; on ultrawide above 1080p with `RX_VK_UI_EDGE_FILL` active, combines the 16:9 band scale and edge-fill strip widening in one pass so the HUD stays constant size between title and 3D scenes while popup dimming still fills the side strips).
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

`HOS_PAD_ART=1` keeps only the picture's geometry -- the four discs' centres and radii, and which letter goes to which: on the first open of `menugf/low/11_ui0.tpf.dcx` the host decodes those sprites' blocks, clears each destination disc's letter box, pastes the letter that belongs there, re-encodes the blocks whose pixels moved, writes the re-wrapped file under `<user>/pad_art` and serves that in its place. The game data itself is never modified, and a file these discs were not measured on (a different length or DCS size) is left as shipped. The shoulder labels' upright L and R read LB and RB the same way: the B is the face badge's own B, box-filtered down to the labels' size and painted on the band. The tilted ZL and ZR are left as shipped unless `HOS_PAD_ART_TRIG=1`, and the second pad picture (`MENU_UI0_Pad02`) is untouched. The A/B swap in menus (`menu_ab_swap=1` in `afterglow_options.ini`, on by default; `HOS_PAD_SPLIT=1|0` in the environment overrides it) is the single switch for both halves: with it on the picture and the tilted triggers come on together, and a `HOS_PAD_ART` or `HOS_PAD_ART_TRIG` that is set still decides its own half.

`HOS_PAD_KBM` (on by default; `HOS_PAD_KBM=0` or `kbm_prompts=0` turns it off) draws the key guide's 33 prompt cells (`SB_UI0_KG_0`, in the same file) a second time, as keycaps and mouse glyphs, when the game first opens `menugf/low/11_ui0.tpf.dcx`. Each cell shows the key bound to the button it stands for, taken from the `key_<button>=` lines (the first key, or the second when the first is empty). The face buttons, shoulders, Plus and Minus get one keycap each. The D-pad and left stick cells show the d-pad keys and the `key_move_*` keys: one key, a pair, or four in a cross. The right stick's direction cells show the `key_cam_*` keys, and the right stick itself shows a mouse with four arrows, since the mouse turns the camera. Left, right and middle are drawn as a mouse with that button marked; the side buttons as M4/M5 keys. A button with no key, or a key with no glyph, keeps the pad's own mark for its whole cell (a pair or cross needs every key). At the first present after the last-used device changes, the host rewrites the key guide atlas in place with the matching cells and the renderer re-uploads it. Pages and hints laid out after the switch show the new set, and rebinding a key on the Controls page redraws the cells that show it.
Prompts already on screen at the switch refresh with it: after the swap the host asks the UI to repaint its views.
The glyphs are drawn in code (no font file) in the shipped prompts' colours, and the game data itself is never modified. It works with or without `HOS_PAD_ART`: with it the pad cells are the repainted ones, without it the shipped ones.

## Tuning the game for your PC

The compiler makes a faster game when it knows which code runs most. Tuning records that while you play and builds the
game again with it. It is off until you ask for it, and the profile stays in `<game>/pgo` on your PC.

1. **Record**: Settings, Advanced, **Record profile** (or `--tune-record`) builds a slower game that takes notes.
2. **Play** it from the launcher for a while, in the places you want faster. It atomically replaces its saved notes every
   30 seconds, so closing the game loses the last half minute at most without growing unboundedly on disk (each run leaves
   one `.profraw` snapshot, typically around 80-150 MB).
3. **Apply**: close the game, then **Apply profile** (or `--tune-apply`) merges the runs and builds the tuned game.

**Reset tuning** (or `--tune-reset`) goes back to the normal game and removes the profile. The three options work
without a window and take the same folders as `--convert`; they refuse while the game runs.

A later conversion or rebuild keeps the tuning. On Windows, an update that translates the game's code anew drops it and
says so; record again then. Tuning needs the converter's or the PC's own `llvm-profdata` and clang profile runtime: the
Windows release has both, and on Linux they come with the `llvm` and `libclang-rt-<version>-dev` packages.

- `HOS_PGO_WRITE=<s>`: seconds between two saves of a recording game (30 by default).
- `LLVM_PROFILE_FILE=<path>`: where it saves them (the launcher sets `<game>/pgo/pgo-%p.profraw`; `%p` is the process id).

## Preparing shaders

```sh
$WORK_DIR/afterglow --prepare-shaders --romfs $GAME_DIR/romfs
```

makes the game's shaders before the game starts, once, on this PC and from its own dump: nothing of the game's shaders ships with Afterglow. The launcher's **Prepare shaders** runs the same. The arguments go in any order. It has three stages, and then the pipelines noted in earlier play:

1. *Scanning game shaders* reads every archive in `<romfs>/shader` (DCX with DFLT or KRAK data) into `afterglow_shaders.bin`: each different shader once, and which ones the game's own files put together.
2. *Translating shaders* writes their Vulkan code to `afterglow_stages.bin` and `afterglow_programs.bin`, and builds the compute pipelines.
3. *Warming GPU pipelines* has the driver compile each program's two shader libraries (`VK_EXT_graphics_pipeline_library`) into `afterglow_libraries.bin`. In play the libraries of each program the game loads are read back on threads of their own, a new pipeline is linked from them in a fraction of a millisecond, and the full build that replaces it runs behind. A library that is not there is never compiled where a draw waits.

On an RTX 4060 with an i5-13400F the network test's 83,941 programs took about 19 minutes, nearly all of it in the third stage, with 1.8 GB of memory at most and 3.5 GB of disk (libraries 2.0 GB, stages 1.0 GB, the scan 0.3 GB). A second run finds everything there and takes 4 seconds. A stopped run goes on where it was, at the next **Prepare shaders**: Play never waits for it. A run that cannot write what it makes (a full disk) ends with `@@error`, exit code 2 and `partial=1` in `afterglow_prepared.txt`, and the launcher shows `Needs update`. An update of Afterglow translates again but keeps the libraries whose shaders came out the same; another GPU driver version starts them over.

NVIDIA's driver packs what it gives out with a dictionary it makes on each PC and keeps in its own shader cache only; once that is cleared, nothing in `afterglow_libraries.bin` can be read. So from the first preparation on, that cache is the folder `afterglow_driver_cache` beside the libraries (`__GL_SHADER_DISK_CACHE_PATH`, unless it is set already): keep the two together. When the driver no longer takes the libraries, the game says so in its log, the launcher shows `Needs update`, and the next run makes them again.

A GPU without `VK_KHR_pipeline_binary` keeps the libraries in its driver's own cache, as many as that holds, and one without fast-linking pipeline libraries leaves the third stage out: the first two still help there.

A driver that crashes on a shader does so once more at most: what was being built is in `afterglow_prepared.bin.warming` until it is done, and what was in there at two crashes is left out from then on (`afterglow_prepared.bin.skip`, until the driver changes).

- `RX_VK_NO_WARM_LIBRARIES=1`: leaves the third stage out (Settings > Advanced, "Prepare shaders without the GPU driver"). `RX_VK_NO_WARM=1` leaves out the compute pipelines as well.
- `RX_VK_WARM_STALL_S=<s>`: a library the driver has not finished in that time is left out, and another thread goes on (180 by default; 0 waits).
- `RX_VK_PRECOMPILE_WORKERS=<n>`: threads for the second and third stage (by default half the CPUs, and all but two).
- `RX_VK_PREPARE_AGAIN=1`: does the translation again.
- `RX_VK_GPL=0`: draws do not link the prepared libraries; `=1` links whatever the preparation left, or what the driver's cache holds. By default they are linked once a preparation is there for this driver and translator.
- `RX_VK_LIBRARIES_AHEAD=0`: reads a library back only when a draw needs it (2 to 3 ms each on the RTX 4060).
- `RX_VK_DRIVER_CACHE_HERE=0`: leaves the driver's cache where it always is.
- `RX_VK_PREPARE_AT_START=1`: with `RX_VK_PRECOMPILE=1`, a start makes the translation itself before the game when a scan is there and it is not done. Off by default.
- `RX_VK_PIPELINE_BINARY=0`, `=1`: whether `VK_KHR_pipeline_binary` is used. By default only by a preparation and once `afterglow_libraries.bin` is there.
- `RX_VK_BIN_FULL_LIST=1`: hands NVIDIA's driver every binary of a library, its dictionary too (2 MB copied into each); other drivers always get them all.
- `RX_VK_WARM_STANDIN=1`: a pipeline whose program was not prepared is first built without the driver's optimizer, on a thread before the others, and replaced by the full build. Off by default: on NVIDIA that build takes 280-320 ms where the full one takes 335-450.
- `RX_VK_NO_STAGE_STORE=1`: ignores `afterglow_stages.bin` in play.
- `RX_VK_COMPUTE_LOCAL_MEM=0`: disables reading compute shader per-thread local memory size from the NVN control section (`+0x68`). On by default.
- `RX_VK_COMPUTED_HANDLE_CANONICAL=1`: canonicalizes shader-computed texture/image handles in `canonical_answer()` so bound descriptors do not spawn duplicate variants. Off by default.
