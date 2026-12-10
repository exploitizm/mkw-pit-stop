<p align="center"><img src="docs/images/icon.svg" width="144" alt="Mario Kart World: Pit Stop icon"></p>

# Mario Kart World: Pit Stop

<!-- i18n-bar:start -->
<p align="center">
  <b>English</b> ·
  <a href="docs/i18n/README.zh-CN.md">简体中文</a> ·
  <a href="docs/i18n/README.es.md">Español</a> ·
  <a href="docs/i18n/README.ar.md">العربية</a> ·
  <a href="docs/i18n/README.hi.md">हिन्दी</a> ·
  <a href="docs/i18n/README.pt-BR.md">Português (Brasil)</a> ·
  <a href="docs/i18n/README.pt-PT.md">Português (Portugal)</a> ·
  <a href="docs/i18n/README.de.md">Deutsch</a>
</p>
<!-- i18n-bar:end -->

<p align="center">
  <b>Mario Kart World, running natively on a jailbroken PS5.</b><br>
  <a href="#install">Install</a> ·
  <a href="#update">Update</a> ·
  <a href="#the-pit-stop-overlay">Pit Stop overlay</a> ·
  <a href="#performance">Performance</a> ·
  <a href="#troubleshooting">Troubleshooting</a> ·
  <a href="#building-from-source">Build from source</a> ·
  <a href="https://github.com/exploitizm/mkw-pit-stop/releases">Releases</a>
</p>

**Pit Stop** (`PPSA99193`) is a PlayStation 5 homebrew port of [**mkw-recomp**](https://github.com/adriadam10/mkw-recomp),
Adrià's static recompilation of *Mario Kart World* (Nintendo Switch 2, versions **1.9.0**, **1.8.0** and **1.0.0**).

- **You bring the game.** It is built from your own dump of your own Switch 2 copy. Nothing of the game is in this
  repository or its releases.
- **Not an emulator.** The game's AArch64 code is translated to C ahead of time and compiled for the PS5's Zen 2 CPU.
  NVN2, the Switch 2 graphics API, is reimplemented on Vulkan (Mesa's RADV for the PS5), and the game's shaders are
  translated to SPIR-V ahead of time. There is no CPU interpreter, JIT or GPU emulation.

> Looking for the **PC version** (Linux or Windows)? That is upstream:
> [**adriadam10/mkw-recomp**](https://github.com/adriadam10/mkw-recomp) ([quick steps below](#playing-on-pc)).

## PS5 features

**Performance and display**
- **Game versions 1.9.0, 1.8.0 and 1.0.0**, all three benchmarked on a base PS5 for each release.
- **60 fps by default:** 59.7-59.8 fps average, 47.5-48.4 fps 1% lows over two Knockout Tour rallies in a row at a
  fixed 1080p, no frame generation ([numbers](#performance)). A 30 fps mode is one setting away.
- **Dynamic frame rate:** when a frame runs long, the game catches up, so races stay at real-time speed.
- Optional **frame generation**, with a 120 Hz display mode where the TV supports it.
- **Memory management for the PS5's shared 12 GiB:** idle game memory is compressed, the game's freed texture memory
  is given back as it frees it, streamed terrain tiles the game moved away from are unbound (about 90% less
  page-table use), and a best-fit allocator keeps the largest free area large. Two rallies in a row kept 446-552 MiB
  free with no out-of-memory relief on any version.
- **Quick, crash-safe saves:** a save writes only the files that changed (under 1 s each), and an interrupted one is
  rolled back at the next start.
- **Home and Control Center:** the game pauses while the PS5's menus are open (rumble, triggers and light bar
  released) and picks up at full speed when you come back.

**Controls and sound**
- Up to **4 DualSense controllers**, one per signed-in PS5 user (guest users work).
- **PlayStation button prompts** and **live button remapping** from the overlay; the console's language is used by
  default.
- **DualSense haptics** for players 1-4, with adjustable strength and an optional texture from the game's sound;
  the **controller speaker** can play Pit Stop's chimes or the TV sound (off by default).
- **Adaptive triggers:** a click on a hop and drift tension on R2, an item click on L2, with a strength slider; relaxed
  in menus and in Pit Stop.
- **Motion controls:** the DualSense's gyro feeds the game's own tilt steering and motion tricks for players 1-4,
  plus an optional **gyro steering** mode for races with sensitivity and dead zone sliders.
- **Dynamic light bar:** with one player it shows the drift's charge (cyan blue, orange, purple), a flash on release
  and on hits, and gold while an item is held behind; in split screen each pad keeps its player's colour.
- **Stereo or 5.1 surround** sound.

**Multiplayer**
- **Split screen** for 2-4 players.
- The game's **local wireless mode over the LAN**: PS5 to PS5, or PS5 to the PC build of the same version.
- **Online play over the internet** through a lobby server: public rooms, private rooms with invite codes, and a
  relay for players behind strict NATs. Set `local_wireless = online` and `lobby = <address>:11461` in `mkw.ini`
  (on the PS5, use the lobby's IP address, not a name), or put an invite code in `net_join`
  ([details](docs/ps5/multiplayer.md#online-lobby-rooms-invite-codes-relay)).
- This uses the game's own local wireless mode, not Nintendo's online service, and every player needs the same build.

**Pit Stop overlay**
- **Options + touchpad click** opens a controller-first settings menu on any screen.
- Quick volume, vibration and **performance HUD** rows: Off, FPS, Full, or **Compact**, a small top-right panel for
  the TV with the frame rate, 1% / 0.1% lows, a graph of the last 120 frame times, the resolution (fixed or dynamic)
  and the PS5's free memory.
- **Mods:** turn installed RomFS mods on and off and set their order, or browse, search and install mods from
  GameBanana on the console; mods that patch code are flagged as not loadable here.
- **Save Backups:** back up your save to a `.zip` (the same format as the PC start screen's backups) and restore one
  at the next start; the save it replaces is kept as a backup first.
- **Trophies:** 18 Pit Stop trophies with a viewer page. A trophy shows the PS5's own trophy banner while the optional
  companion payload runs (`tools/ps5/trophy_companion.py`), a plain system notice otherwise.
- Every settings category, unlock-all hacks, and pages added by mods.

**Install and update**
- **Build on the PS5 itself**, no PC needed, or on a Windows or Linux PC that sends the game over the network.
- Installs over the network, over FTP, or to a USB drive.
- The game plays **straight from your dump** (folder or `.nup`): nothing is copied.
- **Updates keep your saves and settings**; hold **L1 + R1** at start-up to receive an update from the PC, and
  ProsperoStore updates keep your build.

## Known issues

- **Very long sessions:** two Knockout Tour rallies in a row run with no out-of-memory relief on all three versions,
  but longer sessions are not soak-tested. Free memory can still dip in a second rally without a crash (one 1.9.0 run
  went down to 109 MiB free, its rerun to 493 MiB).
- **4K at 30 fps** runs short of memory in a second rally; **1440p** runs like 1080p.
- **Rest Mode** during play is untested; Home and the Control Center pause and resume cleanly.
- **Split screen with 3-4 players** is heavy: frames take ~43 ms. With the dynamic frame rate the race keeps its speed
  at a lower frame rate; it has not been measured there yet.
- **Online play** has been tested only on one machine so far (loopback), not between homes over the internet.
- **First multiplayer race on a course** can drop a player whose shaders are still compiling. Later races work.
- **Sparse texture tiles:** a few stay unloaded from boot, giving minor texture glitches near the start line and a
  black-and-white race intro.
- **Menus:** the mode, character and vehicle select screens still differ slightly from the console.

The full list, with what was measured and tried, is in the [PS5 roadmap](docs/ps5/roadmap.md).

## What you need

| | |
|---|---|
| **Your game dump** | *Mario Kart World* **1.9.0**, **1.8.0** or **1.0.0** (all console-tested), from your own Switch 2, decrypted: `exefs/` + `romfs/` folders, or a `.nup` file. A console dump with the 1.8.0 update in `updates/917504/` works as it is. |
| **A jailbroken PS5** | A payload loader (`etaHEN` or `elfldr`), `kstuff`, and **ShadowMountPlus 1.7 Beta 5** or newer. Firmware support follows your jailbreak ([details](docs/ps5/ps5.md)). |
| **A way to copy files** | An FTP client (FileZilla, WinSCP) with an FTP server on the PS5, or an **exFAT** USB drive. |
| **A PC** *(optional)* | Only if you build on a PC: Windows 10/11 64-bit, or Linux x86-64 / WSL2, about **30 GB** free, on the same network as the PS5. The builders bring their own Python, zig and glslc. |

<details>
<summary>Supported build IDs</summary>

`exefs/main` build ID: 1.9.0 = `f5d2aabbe31e639e`, 1.8.0 = `d00e4f399e411d06`, 1.0.0 = `9e244438c3d8ef1c`. The newest supported version in the dump is built.
</details>

## Install

No ready-to-run game is distributed: you install a small **placeholder** title, then build the game from your dump,
**on the PS5** or **on a PC**. Both give the same result. Full guide: [docs/ps5/installation.md](docs/ps5/installation.md).

### 1. Install the placeholder

1. Download `mkw-pit-stop-<version>-ps5-placeholder-PPSA99193.zip` from
   [**Releases**](https://github.com/exploitizm/mkw-pit-stop/releases) and unzip it.
2. Copy its `PPSA99193` folder to `/data/homebrew/` on the PS5, so `/data/homebrew/PPSA99193/eboot.bin` exists.
3. Let ShadowMountPlus register it, then start **Mario Kart World: Pit Stop**. It shows **Game files missing** and the
   console's IP address. Leave it open.

<p align="center"><img src="docs/images/placeholder-ps5.png" width="560" alt="The placeholder title on the PS5: Game files missing, the console's address, and the PC build's step and progress"></p>

### 2. Build the game — pick one

#### Option A: on the PS5 (no PC)

> Needs a placeholder with **Build on this PS5**: its screen says *"No PC? Press Triangle to build the game on this
> PS5 from your dump."* Releases up to 0.3.0 don't have it yet: use option B with those.

1. **Put your dump on the console**, for example `/data/mkw/` over FTP (fastest), or anywhere on an exFAT USB drive.
   A `.nup` file works too. The game is played from the dump where it is, so **leave it there** afterwards.
2. On the **Game files missing** screen, press **Triangle**.
3. Browse to your dump. A folder that holds the game shows **Mario Kart World 1.9.0** (or 1.8.0/1.0.0) next to its name.
   Open it and press **Square** (for a `.nup`, select the file and press **Cross**).

   | Button | Action |
   |---|---|
   | D-pad / left stick | Move (L / R: ten at a time) |
   | Cross | Open a folder, or choose a `.nup` |
   | Circle | Up one folder |
   | Square | Build from the folder you are in |

4. Check the summary (version, folder, ~800 MB free space needed) and press **Cross**.
5. Wait about **17 minutes** on a base PS5 while it compiles the game code and 11,604 shaders. Keep the screen open.
6. On **Build complete!**, press **Cross** and start the title again.

#### Option B: on a PC

<details open>
<summary><b>Windows 10 / 11</b> (no WSL needed)</summary>

1. Download `mkw-pit-stop-<version>-ps5-builder-windows-x86_64.zip`. Right-click it, **Properties**, tick
   **Unblock**, then extract it to a short folder with 30 GB free, like `C:\PitStop` (not Program Files or OneDrive).
2. Run `mkw.exe`. The setup wizard finds your PS5 on the network (or type the IP from the PS5 screen), then choose
   your dump under **Game files**.
3. Press **Build for PS5**. The PS5 screen shows the progress.

<p align="center"><img src="docs/images/launcher-ps5.png" width="560" alt="The PS5 builder's start screen: your copy chosen, the PS5's address typed in, and the Build for PS5 button"></p>

From a Command Prompt instead:

```bat
prepare_ps5.bat --source "D:\Dumps\MKW" --send 192.168.1.50
```

A failed build is explained in `logs/setup.log` next to `mkw.exe`.
</details>

<details>
<summary><b>Linux / WSL2</b></summary>

1. Download `mkw-pit-stop-<version>-ps5-builder-linux-x86_64.tar.zst`, check it against `SHA256SUMS`, and unpack it:

   ```bash
   tar --zstd -xf mkw-pit-stop-*-ps5-builder-linux-x86_64.tar.zst
   cd mkw-pit-stop-*
   ```

2. Build and send, with the builder's own Python (your system's `python3` may be too old or lack modules):

   ```bash
   ./setup/python/bin/python3 prepare_ps5.py --source /path/to/your/mkw-dump --out ./PPSA99193 --send 192.168.1.50
   ```

The script detects your version, translates and compiles the game code, translates all shaders, packs the RomFS
into `romfs.nup` and the shaders into `spirv.nup`, and sends everything to the PS5, which checks each file by SHA-256.
If the receiver doesn't answer but the PS5 runs an FTP server (port 2121 or 1337), it installs over FTP instead.

Don't copy `PPSA99193` to the PS5 by hand: it also holds a loose `spirv/` folder (~46,000 files) the title never
reads. `--send` and `--usb` leave it out.
</details>

When the PS5 shows **Transfer complete!**, press **Cross** and start **Mario Kart World: Pit Stop** again.

**Dump already on the PS5?** Tick **My game files are already on the PS5** (Windows) or pass
`--console-game /data/mkw` (Linux): only the game code and shaders are sent.

**No network?** Choose **To a USB drive** (Windows) or `--usb /path/to/drive` (Linux). The title goes to
`homebrew/PPSA99193` on an exFAT drive (~25 GB free), where ShadowMountPlus finds it. Skip the placeholder in that
case, or remove `/data/homebrew/PPSA99193` so only one copy is registered.

## Update

Your saves and `mkw.ini` settings are always kept. Full guide: [docs/ps5/updating.md](docs/ps5/updating.md).

| You want to… | Do this |
|---|---|
| **Install a new Pit Stop release** (built on the PS5) | Copy the new placeholder's `PPSA99193` folder over `/data/homebrew/PPSA99193`, start the title, press **Triangle**, choose the same dump, **Square**, **Cross**. |
| **Install a new Pit Stop release** (built on a PC) | Hold **L1 + R1** while starting the title to open the receiver (**Ready to receive an update**). Unpack the new builder over the old one and build again: only changed files are sent. |
| **Move to a newer game version** (e.g. 1.0.0 → 1.8.0) | Add the update to your dump (`updates/917504/` beside the base game, or a `.nup` with it) and build again. The newest version found is built. |
| **Move your dump** (e.g. USB → internal) | Move it, then build again from its new place on the PS5. |

> A title built before the **L1 + R1** option existed needs the new placeholder copied over it by FTP once (or the
> update from ProsperoStore). On a USB drive, just build to the drive again.

## The Pit Stop overlay

Press **Options + touchpad click** (or **F1** on PC) on any screen ([design notes](docs/ps5/pit-stop.md)).

| Control | Action |
|---|---|
| **Options + touchpad click** | Open / close |
| **Up / Down** (d-pad or left stick) | Move one row |
| **Left / Right** | Change the setting |
| **Cross / Circle** | Confirm / Back (follows your Nintendo or Xbox layout) |
| **L1 / R1** | Previous / next category in **All settings** |

- **Quick rows:** Master volume (0-100%), Vibration strength (0-300%), Performance HUD (Off, FPS, Compact, Full).
- **All settings:** Display, Graphics, Controls (live button remapping), Audio, General, Advanced, Multiplayer, and
  **Hacks** (dynamic frame rate, unlock all drivers, vehicles, stickers and the Special Cup), then **Mods**
  (installed mods and GameBanana), **Save Backups** and **Trophies**. Mods can add pages.
- Changes save automatically to `mkw.ini` in the title folder.

## Troubleshooting

| What you see | What to do |
|---|---|
| No **Triangle** line on the placeholder | That placeholder has no builder. Use a newer release, or build on a PC. |
| The folder list shows no game | Open the folder that holds `exefs/` and `romfs/` (or `updates/`), or select the `.nup`. |
| "an incomplete copy" / "another version's than its exefs/main" | `romfs/` is missing files, or `exefs/` and `romfs/` come from different versions: copy both again from one dump. |
| **Game files missing** again after a build | The dump was moved, renamed or unplugged. Put it back, or build again from its new place. |
| PC builder stuck on **Waiting for connection** | Check the IP, and that the PC and PS5 are on the same network. |

More cases in [docs/ps5/installation.md](docs/ps5/installation.md#when-something-goes-wrong).

## Performance

Base PS5, the release benchmark (`tools/ps5/release_verify.py`): two Knockout Tour rallies in a row, fixed 1080p,
60 fps, frame generation off, warm shader cache. One run per version, ps5-0.5.0 (10/12/2026):

| Game | Average | 1% low | 0.1% low | Lowest free memory | Out-of-memory reliefs / crashes |
|---|---:|---:|---:|---:|---:|
| **1.9.0** | 59.8 fps | 48.4 fps | 32.0 fps | 493 MiB | 0 / 0 |
| **1.8.0** | 59.8 fps | 48.3 fps | 31.5 fps | 552 MiB | 0 / 0 |
| **1.0.0** | 59.7 fps | 47.5 fps | 29.7 fps | 446 MiB | 0 / 0 |

Two rallies on 1.8.0 on 06/12/2026, before the memory work above and with the same settings: 59.3 fps average,
37.4 fps 1% low, 23.7 fps 0.1% low, 42 MiB free at the lowest, 51 frames over 50 ms (now 20-34).

Other resolutions (1.8.0, two rallies, 08/12/2026, an earlier build): fixed **1440p** at 60 fps 59.6 fps average,
43.7 fps 1% low, 447 MiB free, no relief: the race is CPU-bound, as at 1080p. Fixed **4K** at 30 fps 30.1 fps
average, 28.1 fps 1% low, but memory ran short in the second rally (4 out-of-memory reliefs).

**Split screen** (24/11/2026, held at 30 fps, before the dynamic frame rate): 2 players 30.0 fps at full speed,
3 players 23.3 fps (0.78x), 4 players 22.7 fps (0.75x). With the dynamic frame rate (27/11/2026): 1 player 57.6 fps
and 2 players 45.4 fps, both at full speed.

What was measured and what is left: [roadmap](docs/ps5/roadmap.md), [frame rate notes](docs/ps5/ps5.md#frame-rate),
release gate and baselines: [release plan](docs/ps5/release-plan.md). PC numbers:
[docs/project/performance.md](docs/project/performance.md).

<details>
<summary>Full benchmark history</summary>

Earlier numbers come from the Grand Prix benchmark (`tools/ps5/bench.py`, game 1.8.0, 210 s of racing, 1080p, frame
generation off), which is lighter than two Knockout rallies:

| Build | Average | 1% low | Notes |
|---|---|---|---|
| `main` after PR #65 (03/12/2026) | 16.9 ms (59.3-59.4 fps) | 43.8-45.1 fps | Runtime PGO + ThinLTO, texture heap fixes; two runs |
| `main` 30/11/2026 | 16.8 ms (59.5-59.6 fps) | 43.1-43.8 fps | Three runs, race speed 0.97x |
| 0.3.0 code (24/11/2026) | 17.0 ms (58.8 fps) | 43.1 fps | Race speed 0.98x |

| Date | Frame rate setting | Average frame time | Typical frame | 1% low | Race speed |
|---|---|---|---|---|---|
| 03/12/2026, after PR #65 | 60 fps (the default) | 16.9 ms (59.3-59.4 fps) | (not logged) | 43.8-45.1 fps | (not logged) |
| 03/12/2026, before PR #65 | 60 fps (the default) | 17.1-17.3 ms (57.7-58.5 fps) | (not logged) | 35.5-38.1 fps | 0.97x |
| 30/11/2026 | 60 fps (the default) | 16.8 ms (59.5-59.6 fps) | 16.7 ms (at the cap) | 43.1-43.8 fps | 0.97x |
| 24/11/2026 | 60 fps (the default) | 17.0 ms (58.8 fps) | 16.7 ms (at the cap) | 43.1 fps | 0.98x |
| 22/11/2026 | 60 fps (the default) | 17.1 ms (58.5 fps) | 16.8 ms | 42.1 fps | 0.97x |
| 20/11/2026 | 60 fps (the new default) | 17.0-17.4 ms (57-59 fps) | 16.7 ms (at the cap) | 35-41 fps | 0.95-0.98x |
| 16/11/2026 | 30 fps (the previous default) | 33.3 ms | 33.3 ms | | 1.00x |

- **03/12, after PR #65:** two runs of the fix build (`ARM_DEFER_MAX` back to 1 MiB, texture heap discards in runs,
  runtime PGO + ThinLTO). It fixed the regression of the row below.
- **03/12, before PR #65:** three runs of `main` at `ps5-0.3.0-187-g0398b335` (after PRs #59 and #62), without
  `MKW_TRACE=perf`: 0.1% low 25.8-27.2 fps, worst frame 178-180 ms, 19-27 of ~12,200 frames over 33.3 ms. A control
  run of the 30/11 build on the same console the same morning gave 16.80 ms and 43.9 fps, so it was the code; the
  cause was the 8 MiB deferred-arm limit.
- **30/11:** three runs of `main` at `ps5-0.3.0-112-g39a6772c` (after the CCX pinning fix, PR #52), without
  `MKW_TRACE=perf`: 0.1% low 22.7-23.8 fps, worst frame 177-199 ms, 23-24 of ~12,500 frames over 33.3 ms.
- **24/11:** one run of `ps5-0.2.1-31-g23b2024` (memory fixes for issue 11): 0.1% low 21.9 fps, worst frame 63.7 ms.
- **22/11:** one run of `v0.1.17-153-g30b6f62` (after the 0.1.17 merge): 0.1% low 25.8 fps, worst frame 77.6 ms.
- Rows before 30/11 were measured with `MKW_TRACE=perf` on, which costs a little.

**Split screen at the 30 fps cap** (24/11/2026, `ps5-0.2.1-31-g23b2024`, every player scripted):

| Players | Average frame time | Typical frame | 1% low | 0.1% low | Worst frame | Race speed |
|---|---|---|---|---|---|---|
| 2 | 33.4 ms (30.0 fps) | 33.3 ms (at the cap) | 25.9 fps | 15.7 fps | 80 ms | 1.00x |
| 3 | 43.0 ms (23.3 fps) | 43.6 ms | 17.3 fps | 13.3 fps | 87 ms | 0.78x |
| 4 | 44.1 ms (22.7 fps) | 44.8 ms | 16.9 fps | 11.1 fps | 105 ms | 0.75x |

**Split screen uncapped at 60 fps** (22/11/2026, `ps5-0.1.0-12-g77aae4a`):

| Players | Average frame time | Typical frame | 1% low | 0.1% low | Worst frame | Race speed |
|---|---|---|---|---|---|---|
| 1 | 17.1 ms (58.6 fps) | 16.7 ms | 39.8 fps | 20.5 fps | 74 ms | 0.98x |
| 2 | 21.7 ms (46.2 fps) | 21.3 ms | 32.2 fps | 18.6 fps | 70 ms | 0.77x |
| 3 | 41.9 ms (23.9 fps) | 42.2 ms | 19.5 fps | 14.3 fps | 99 ms | 0.40x |
| 4 | 41.9 ms (23.9 fps) | 42.7 ms | 19.2 fps | 14.2 fps | 99 ms | 0.40x |

Without the dynamic frame rate, the game counts every frame as 1/60 s (or 1/30 s at the cap), so slower frames make
the race run in slow motion. The 30 fps split-screen cap is now an off-by-default hack (`split_fps`); the dynamic
frame rate (`MKW_DYN_FPS`, on in the PS5 profile) keeps the race at full speed instead.
</details>

## Playing on PC

From upstream [mkw-recomp](https://github.com/adriadam10/mkw-recomp):

1. Dump Mario Kart World 1.0.0, 1.8.0 or 1.9.0 from your Switch 2 (`exefs/` and `romfs/`, decrypted).
2. Download the launcher from [mkw-recomp Releases](https://github.com/adriadam10/mkw-recomp/releases): the
   `.AppImage` on Linux (glibc 2.31+), the `.zip` on Windows. About 30 GB free is needed.
3. Run it, open **Game files**, point it at your dump, press **Prepare**, then **Play**.

<p align="center">
  <img src="docs/images/launcher-files.png" width="400" alt="The start screen's Game files page before the setup">
  <img src="docs/images/launcher-main.png" width="400" alt="The start screen once the game is set up">
</p>

## Building from source

<details>
<summary>PS5 title (<code>PPSA99193</code>)</summary>

From a source checkout the tools need **Python 3.14+** and the modules in `uv.lock`: run `uv sync` once, then use
`uv run python` in place of `python3` below. The pinned `PS5_VulkanTemplate`, `PS5_Vulkan`, `PS5_Mesa` and
`PS5_PayloadSDK` checkouts are described in [docs/ps5/ps5.md](docs/ps5/ps5.md) and [tools/ps5/README.md](tools/ps5/README.md).

```bash
python3 recomp/gen.py --exefs "$MKW_GAME/exefs" --guest-layout ps5-high144 \
    --out build/ps5-game/generated --patches recomp/patches-mkw.txt
python3 tools/shaders/extract.py && python3 tools/shaders/translate.py
python3 tools/ps5/build_game.py --stack "$stack" --include "$headers" \
    --generated build/ps5-game/generated --exefs "$MKW_GAME/exefs"
python3 tools/ps5/deploy.py <PS5_IP> --game
```

To pack a game-free builder release (the runtime is built with ThinLTO, and with PGO when `build/pgo/rt.profdata`
exists; `release_ps5.py` refuses a runtime built without them):

```bash
python3 tools/ps5/build_game.py --stack "$stack" --include "$headers" --inventory
python3 tools/ps5/release_ps5.py --stack "$stack" --version 0.1.0
```
</details>

<details>
<summary>Linux and Windows desktop builds</summary>

Details in [tools/build/README.md](tools/build/README.md):

```bash
python3 recomp/gen.py --exefs game/exefs --out build/generated --jobs 8 --patches recomp/patches-mkw.txt
python3 tools/shaders/extract.py && python3 tools/shaders/translate.py
python3 tools/build/build.py              # build/mkw; --target windows builds mkw.exe with llvm-mingw
build/mkw
```
</details>

### Repository layout

| Folder | Contents |
|---|---|
| [recomp/](recomp/README.md) | The generator: AArch64 → C |
| [rlift/](rlift/README.md) | `rlift`, the generator in C (byte-identical to `recomp/gen.py`), for building on the PS5 without Python |
| [ps5build/](ps5build/README.md) | The code half of a PS5 build in one process (lift, compile, link, sign, all in memory), for building on the PS5 |
| [ps5link/](ps5link/README.md) | `ps5link`, the PS5 module writer and fake-SELF signer in C (byte-identical to PS5_Vulkan's GPL tool) |
| [runtime/](runtime/README.md) | What plays the console: kernel, memory, SDK replacements, NVN2 over Vulkan, audio, input, Pit Stop and launcher |
| [sm86/](sm86/README.md) | The shader translator: SM86 SASS → GLSL → SPIR-V |
| [tools/](tools/README.md) | Analysis, setup, build, PS5 packaging, game runs and diagnostics |
| [tests/](tests/README.md) | Tests without the game or a GPU, in the CI on Linux and Windows |
| [docs/](docs/README.md) | PS5 install and update guides, architecture, Pit Stop, research, sources, roadmap and performance |
| [i18n/](i18n/README.md) | The menu's texts as gettext files (`mkw.pot`, one `.po` per language) |
| [server/](server/README.md) | The lobby server for online local-wireless play (`server/lobby`) |
| `.github/` | CI, issue and pull request templates |

At the root: `pyproject.toml` and `uv.lock` (the tools' Python environment), `Makefile` (release and CI shortcuts),
`.gitignore`, `.gitattributes` (lists every pull request appends to, merged as a union), `LICENSE`,
`CONTRIBUTING.md`, `CHANGELOG.md` (each release's notes) and `AGENTS.md` (a guide for coding agents).

## Reporting bugs

Open an issue on [this fork's issue tracker](https://github.com/exploitizm/mkw-pit-stop/issues) (see
[CONTRIBUTING.md](CONTRIBUTING.md)) and attach:

- the console kernel log (`klog`, lines starting with `[Mario Kart World: Pit Stop]`),
- `logs/setup.log` from the builder folder, if you built on a PC,
- for PC issues, `logs/mkw.log` and `logs/setup.log`.

Never attach game files, dumps, or an `eboot.bin` built from your dump.

## Licenses, credits and disclaimer

The source code here is under the [MIT License](LICENSE) (`Copyright (c) 2026 Adrià`).

**PS5 release files are GPL-3.0-or-later.** Every PS5 title links the payload SDK fork's platform layer and
`PS5_Vulkan`'s start-up code (GPL-3.0-or-later), so the placeholder, the builder's `ps5-bundle/` and every title built
with them are GPL-3.0-or-later as a whole; mkw-recomp's own code stays MIT. Each release carries `LEGAL.txt`,
`licenses/` and the complete source of every part (`source/*.tar.gz`, listed in `source/SOURCES.txt`), made by
[tools/ps5/release_notices.py](tools/ps5/release_notices.py).

<details>
<summary>Credits</summary>

- **Upstream:** [**mkw-recomp**](https://github.com/adriadam10/mkw-recomp) by Adrià: the AArch64 → C lifter, Switch 2
  kernel and `nn::*` SDK replacements, the NVN2-over-Vulkan renderer and the offline SM86 → SPIR-V shader translator.
- **MIT and permissive projects** (`LICENSE.*` files in [recomp/](recomp/), [runtime/](runtime/),
  [sm86/decode/](sm86/decode/) and [runtime/third_party/](runtime/third_party/README.md)):
  [totk-pc-recomp](https://github.com/valentderah/totk-pc-recomp) and its Linux port,
  [SavageWindRecomp](https://github.com/Revivedx/SavageWindRecomp),
  [DocumentSASS](https://github.com/0xD0GF00D/DocumentSASS),
  [nvsass-disassembler](https://github.com/reoLantern/nvsass-disassembler),
  [Ryujinx](https://git.ryujinx.app/ryubing/ryujinx), [Mesa NAK](https://gitlab.freedesktop.org/mesa/mesa/-/tree/main/src/nouveau/compiler),
  [mario-kart-world-save-editor](https://github.com/Ca1nM/mario-kart-world-save-editor), Dear ImGui,
  [bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo), AMD FidelityFX FSR 1, Vulkan Memory Allocator, Roboto and
  Lato.
- **PS5 toolchain and runtime:** [PS5_VulkanTemplate](https://github.com/mihawk-99/PS5_VulkanTemplate) (MIT, Sascha
  Willems and Mihawk), [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) (MIT, RADV for PS5),
  [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) and [PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK)
  (GPL-3.0-or-later, Mihawk and [John Törnblom / ps5-payload-dev](https://github.com/ps5-payload-dev/sdk)), and
  [ShadowMountPlus](https://github.com/drakmor/shadowMountPlus).
- **Research and design ideas only** (no code copied from GPL or unlicensed projects): eden-nx2, Hookshot,
  PS5_Hookshot, EglantinePS5, AnyPS5, prosper and shadPS4. Every source is listed in
  [docs/project/research.md](docs/project/research.md#sources).
</details>

**Disclaimer:** *Mario Kart World* and *Mario* are trademarks of Nintendo. "PlayStation" and "PS5" are trademarks of
Sony Interactive Entertainment Inc. This project is not affiliated with or endorsed by Nintendo, Sony Interactive
Entertainment or any game publisher, contains no game code, shaders or assets, and does not help to obtain them.
