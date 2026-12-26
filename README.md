# <img src="branding/afterglow-sigil.svg" alt="" width="40" align="top"> Afterglow

Afterglow lets you play *The Duskbloods* natively on your PC. It's not an emulator: it converts the game you already own into a real Linux or Windows program, once, on your own machine.

**Nothing from the game ships with Afterglow.** You need your own dump of the game.

## Is it ready?

Mostly playable, still a work in progress. The game boots, reaches the title menu and plays in-game. Known problems right now:

- Some walls show stripes that look like hatching.
- The settings overlay's font has no Chinese, Japanese, Korean, Greek or Cyrillic letters. Those come from your system font, or show as boxes if you don't have one.
- The chapel cutscene sometimes crashes, more often when the game runs below 20 fps.
- Heavy scenes like the chapel don't hold 60 fps yet on mid-range graphics cards.

## What you need

- **A 64-bit PC running Linux or Windows.** macOS on Apple silicon works too, but only if you [build it yourself](docs/BUILDING.md#on-macos-apple-silicon).
- **A graphics card with mesh shader support in Vulkan.** In practice that's an AMD RX 6000 or newer, an NVIDIA RTX 20 series or newer, or an Intel Arc card, with an up-to-date driver.
- **16 GB of RAM and 6 GB of video memory** work. More helps.
- **About 4 GB of free disk space** for the converted game, on top of the dump itself.
- **Your own dump of *THE DUSKBLOODS NETWORK TEST***, the version the beta plays, unpacked into a folder. The launcher looks for a folder like `THE DUSKBLOODS NETWORK TEST VER` with `base/exefs/main` and `base/romfs` inside. Packed game files (NSP, XCI and similar) won't work: unpack them with your own keys first. Afterglow never does that for you.

## Getting started

1. **Download the latest release** from the [releases page](https://git.duskbluds.com/Afterglow/afterglow/releases):
   - Linux: `afterglow-<version>-linux-x86_64.AppImage`
   - Windows: `afterglow-<version>-windows-x86_64.zip`
2. **Open the launcher.**
   - Linux: make the AppImage executable (right-click → Properties → "Allow executing", or `chmod +x afterglow-*.AppImage`), then double-click it.
   - Windows: unzip it into a folder of its own and run `afterglow.exe`.
3. **Choose your game folder.** Click **Choose my game folder...** and pick your unpacked dump. The launcher checks that it's the right version.
4. **Click Convert my game.** This turns the game into a native program, and everything it needs comes with the download. It takes a while (expect minutes, not seconds) and a progress bar shows how far along it is. You only do this once.
   If the launcher says your processor is too old, use **Convert for an older processor** instead.
5. **Click Play.**

From then on, just open the launcher and press **Play**. When a new version comes out, the launcher offers it under **Check for updates**, and if the game has to be rebuilt afterwards, the main button turns into **Rebuild**. On Windows it turns into **Convert my game** instead, with the note "the launcher was updated: convert the game again to get the fixes"; it converts for the same processor as last time. Under Nix the launcher says updates come from Nix instead, and `nix flake update` (or `nix profile upgrade afterglow`) brings them in; `afterglow` follows the newest prerelease and switches to the stable package once one is pinned, so an existing source-build profile install moves to the AppImage wrapper on upgrade (install `.#afterglow-git` to keep the source build).

## Settings and controls

- **In the launcher:** the gear icon opens **Settings**: display, graphics, controls and key bindings. Its **Test my controller** button shows exactly what the game sees from your pads and keyboard.
- **In the game:** press `Insert` or `F1`, or hold `Select` + `Start` together on a controller (`−` and `+` on a Nintendo-style pad), to open the Afterglow overlay. It has the same options: resolution, window mode, frame rate limit, render scale, upscaling, ultrawide modes, mouse camera, effects and more. Close it with `Esc` or the same keys.

Controllers and keyboard plus mouse both work, and the on-screen button prompts follow whichever you used last.

When the game asks you to type text, `HOS_SWKBD=1` opens an on-screen keyboard instead of the fallback name: a key grid on a controller, a text box on keyboard and mouse; see [the options page](docs/OPTIONS.md#running).

Ultrawide monitors are picked up automatically. If the HUD or menus look wrong, try the other options in the **Ultrawide** row.

## Online play

The game runs offline by default. Afterglow starts a small built-in server on your own PC, so the title screen's online checks pass without connecting anywhere.

**Duskbluds multiplayer** (Windows and Linux): open **Settings**, then the **Online** tab, pick a name and press **Sign in**. This downloads the multiplayer plugin, with its lobbies, text chat and voice chat, and signs you in to the Duskbluds server. You play with everyone there, on the emulator or on Afterglow. From then on each start fetches a new version by itself when there is one; the server only lets the newest one play. Until you sign in, nothing is downloaded and the game stays offline, and **Play online** on the same tab turns it off again.

There are two other ways online, under **Other ways online** on that tab:

- **An online package** (Windows only): if you were given one, choose its folder in the **Online package** row.
- **Your own server details:** here or in the in-game overlay's **Online** tab. It takes a server address, its certificate, a ticket file and a pass file. **Check server** tests the connection before you start. See [the options page](docs/OPTIONS.md#running) for the details.

## Something went wrong?

- **The launcher refuses your game folder:** make sure you picked the unpacked folder (the one with `base` inside) and that it's the network test version. The message says what it found.
- **"Afterglow is already running from this game folder":** another copy of the game is still open on this folder, maybe hidden or stuck. Close it (or end `afterglow` in Task Manager / your system monitor), then press **Play** again.
- **Not enough disk space:** the launcher says how much it needs and where. Free some space, or choose another drive for the **Native game** folder.
- **Crashes or graphics bugs:** in the launcher, click **Collect my logs**. That creates `logs/afterglow-logs.zip` in the game folder with your PC's personal details removed. Nothing is uploaded. Attach it to a bug report along with your CPU, graphics card and driver version.

<details>
<summary>Checking that your download is genuine (optional)</summary>

Every release comes with `afterglow-manifest.json`, which lists the SHA-256 of each file, and `afterglow-manifest.json.sig`, an Ed25519 signature over that manifest. The launcher checks both before it installs an update. Releases from before manifest signing was added, including the old rolling `prerelease`, have no `.sig`. To check a download by hand, with the release's files in the current folder:

```sh
TAG=v0.3.7 VER=0.3.7
curl -fsSLO https://git.duskbluds.com/Afterglow/afterglow/releases/download/$TAG/afterglow-manifest.json
curl -fsSLO https://git.duskbluds.com/Afterglow/afterglow/releases/download/$TAG/afterglow-manifest.json.sig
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

`Signature Verified Successfully` means the manifest came from the release key, and the `sha256sum` line must match the `sha256` the manifest lists for that file.

</details>

## For developers and tinkerers

- [Building from source](docs/BUILDING.md): how the port works, the toolchain, building on Linux, Windows, macOS and with Nix, and the launcher.
- [Command line, online and environment options](docs/OPTIONS.md): running the game without the launcher, online server settings, and every environment variable.
- Coding agents should read [`AGENTS.md`](AGENTS.md) first.

## Helping out

Help is welcome and really appreciated, whether it's code, testing or bug reports. We especially need:

- **Testing on real Windows.** Most Windows testing so far happened under Wine.
- **Testing on hardware we don't have:** NVIDIA cards on Linux, NVIDIA and AMD cards on Windows, and Intel CPUs and GPUs on both. A report with your CPU, GPU, driver version and the zip from **Collect my logs** helps a lot.

## Legal

You must own the game and dump it yourself. Don't open issues or pull requests that contain game files, keys or generated C. `scripts/check_content.sh` checks the tree for them.

Licensed under GPL-3.0-or-later; see `LICENSE`. Third-party code and its licenses are listed in `THIRD_PARTY_NOTICES.md`.
Release downloads include a plain-text `SOURCE` file (in the root of the Windows zip and at `usr/share/licenses/afterglow/SOURCE` in the AppImage) naming the exact commit and release tag of the build and linking to the repository archive `.tar.gz` and `.zip` for that commit. The source archive is not bundled inside the release.
The overlay's serif face is EB Garamond, embedded in the renderer under the SIL Open Font License 1.1 (see `THIRD_PARTY_NOTICES.md`).

*The Duskbloods* is a trademark of its owners. This project is not affiliated with or endorsed by them.
