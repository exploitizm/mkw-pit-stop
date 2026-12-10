# Pit Stop

Pit Stop replaces the in-game F1 settings overlay. It opens with **Resume** selected. Under that are **Master volume**,
**Vibration strength**, **Performance HUD**, and **All settings**, in that order. The first three settings are live
and also appear in their respective categories. Each reads the same setting wherever it appears.

## Screen

Dim the presented game image and keep it visible on the right. Use an opaque navy surface for the left-hand list,
a yellow filled row with dark type for focus, white text for the other rows, and pale cyan for arrows and headings.
An angled blue edge, a small checker strip, and a dashed lane marking behind the lower-right help panel give the
overlay a Mario Kart World look. Draw these with ImGui rectangles and triangles and use the embedded Roboto. The
live game image provides the scenery.

At 1920 × 1080, start with 96 px side margins, a 72 px top margin, a 62 px title, 30 px row labels, 68 px rows,
and 22 px help and footer text. Show up to six rows and scroll by whole rows as focus moves. Keep values aligned on
the right and indicate when more rows are available. The help panel gives the focused option's description and
its restart or lock status. Scale from the available width and height. At narrow aspect ratios, place help below
the list and reduce the number of visible rows before reducing type size. Check the longest Spanish and Russian
labels at 720p.

## Controller

| DualSense | Behaviour |
|---|---|
| Options + touchpad click | Open or close from any screen. Keep F1 as the desktop equivalent. |
| D-pad or left stick up/down | Move one row. Hold to repeat. Stop at the first and last rows. |
| D-pad or left stick left/right | Adjust the focused value. Stop at the ends. Toggle values use left for Off and right for On. |
| Circle (confirm) | Open a category, activate an action, or toggle a switch. Numeric and enumerated settings use left/right. |
| Cross (back) | Return one screen and restore its row and scroll position. Close from Pit Stop. |
| L1/R1 | Switch to the previous or next category from a settings page. Stop at the ends. |

All settings opens a vertical list of Display, Graphics, Controls, Audio, Game, Menu, Advanced, Hacks, and Quit game.
Each category remembers its last focus during the overlay session. Back from a category returns to its entry in
All settings. Quit and Reset all settings open confirmations with the safe action focused. Category shortcuts and
underlying row controls are inactive while a confirmation or binding capture is open.

Confirm and back follow the gameplay layout, as the game's own menus do: in the Nintendo layout (the DualSense's default,
the Switch's positions) the east button confirms and the south one goes back, Circle and Cross; in the Xbox layout south
confirms. Show footer prompts for the focused row and active screen. Use Circle/Cross on DualSense, A/B on Xbox and Nintendo
controllers, and Enter/Esc on keyboard. Use the matching physical button for each prompt. Desktop keeps arrows,
Q/E for categories, and mouse support for rows and visible value arrows.

Controls opens a controller binding list with one focusable row per game action. Confirm (Circle) starts capture, and
capture waits for it to be released before taking the next input. Tap back (Cross) to assign it, or hold it for 600 ms to
cancel. Esc also cancels. Use the current five-second timeout and restore the binding row on exit. Report swaps and
keep the overlay buttons usable after any remap. Desktop users can access the existing keyboard and mouse binding
cells from Controls.

## Runtime integration

- Replace the layout in [menu.cpp](../../runtime/ui/menu/menu.cpp) at the existing ImGui overlay entry point. Use the
  current Vulkan present pass and font atlas. Put the theme in the overlay's style scope, since the launcher also
  uses [menu_look.cpp](../../runtime/ui/menu/menu_look.cpp).
- Track screen, modal, focused row ID and scroll position in the menu. Keep one navigation path per frame. Route
  controller and keyboard commands through that state and use ImGui hit targets for pointer input. Apply the existing
  stick hysteresis (0.50 to engage, 0.35 to release). Arm menu input on neutral after opening or reconnecting, and
  consume the transition press before changing screens. Keep the guest input block and release gate in
  [input.c](../../runtime/input/input.c).
- The menu-pad snapshot takes physical positions and the left stick from the same SDL or PS5 sample. Navigation
  and labels follow physical buttons so a game binding cannot strand the user in Pit Stop. Physical Start/Back
  uses a release latch for controller opening. The input path keeps the
  keyboard shortcut and gameplay mapping separate from the overlay's physical controls. If the two chord buttons
  arrive on separate polls, keep the current single-button behaviour and suppress the chord once both are held.
  Reuse the [pad glyph drawing](../../runtime/ui/glyphs/pad_icons.h) and use text for buttons without a glyph.
- Reuse the setting definitions, labels, actions and quality preset logic in
  [settings_tabs.cpp](../../runtime/ui/menu/settings_tabs.cpp). Expose category bodies to Pit Stop independently of
  the existing tab bar, which the launcher keeps using. The quick rows use `MKW_VOLUME` (0–100% in steps of 5),
  `MKW_RUMBLE_STRENGTH` (0–300% in steps of 10) and `MKW_PERF_OVERLAY` (Off, FPS, Compact, Full). Compact is a
  small panel in the top right corner for TV play: the frame rate (game/shown with frame generation), frame time and
  1 % / 0.1 % lows coloured against the target rate, a graph of the last 120 game frame times with guides at 16.7 and
  33.3 ms, the picture's lines with FIX or DYN (`MKW_FIXED_RES`) and the target rate, and on the PS5 the free direct
  memory and its largest area (`DMEM` / `MAX` in MiB, amber under 300 / 128, red under 128 / 32). The memory is read
  once a second by the VMA headroom thread, never on the present thread (`plat_mem_dmem_last`); with
  `MKW_VRAM_HEADROOM=0` that row stays empty. Compact starts none of Full's sampling.
  Keep the [cfg metadata](../../runtime/core/base/cfg.h) as the source for defaults, environment locks and restart
  flags. The runtime exposes the existing catalogue, with platform-specific rows where supported.
- Reuse setting writes, debounced persistence and reset from
  [option_rows.cpp](../../runtime/ui/menu/option_rows.cpp) and the existing binding edit logic in
  [binds_page.cpp](../../runtime/ui/menu/binds_page.cpp). A failed save should say the change is active for the
  session. The PS5 build keeps using `/app0/mkw.ini`.
  The settings worker coalesces writes. Window shutdown waits for it to finish before exiting.
- On PS5, route desktop-only features through platform availability. The current PS5 window fixes the client
  dimensions to its output mode, motion comes from the DualSense through its own thread (`input/ps5_motion_pad.c`, T-040), and the platform stubs for
  opening a folder and copying to the clipboard return failure. Show controls and actions where their backends work.
- Rows the PS5 build leaves out (20/11/2026, `settings_tabs.cpp` under `MKW_PS5_NATIVE`), each because it does nothing
  or the wrong thing on the console: fullscreen and window size (no window), graphics card (one device), presentation
  mode (VideoOut's own vsynced present), aspect (the TV's 16:9: the ultrawide modes and "fit the window" have nothing to
  fit), HDR (the swapchain is SDR, `ps5_window.c` `wsys_hdr`), Auto-set (it reads the card's dedicated memory and took
  the PS5's shared memory for a light card: Medium at 720p), VRR (VideoOut runs at the TV's fixed rate), speakers 5.1 and
  background mute (AudioOut opens stereo, the title has no window to leave), keyboard button icons, trigger
  rumble, Switch 2 and DSU controllers, mouse and keyboard rows, Discord, the update check and start screen, free cores
  (the game crashes) and the 1 ms timer (Windows'), memory mode (mirroring is a discrete card's, untested on shared
  memory), Vulkan validation (no layer in the title), and the freeze keys (keyboard).
- Rows only the PS5 build has (Controls, T-036): DualSense haptics (On, or Classic rumble: the two emulated motors;
  `MKW_PS5_HAPTICS`, at the next start), haptics strength (`MKW_PS5_HAPTICS_GAIN` 0.5-4), sound-coupled haptics
  (`MKW_PS5_HAPTICS_AUDIO` 0-1: the game sound's 30-180 Hz band as a texture under the rumble), controller speaker (Off,
  Pit Stop chimes, TV sound mirrored with the music in it; `MKW_PS5_PAD_SPEAKER`, at the next start) and its volume (`MKW_PS5_PAD_SPEAKER_VOL`
  0-1). The `probe` value of the two switches, a check of each pad at start, stays an `mkw.ini` setting
  ([ps5_haptics.c](../../runtime/platform/ps5_haptics.c), [ps5_pad_speaker.c](../../runtime/platform/ps5_pad_speaker.c)).
- Rows only the PS5 build has (Controls, T-039): adaptive triggers (`MKW_PS5_TRIGGERS`, at the next start; `always`,
  active in menus too, and `probe`, each effect played once at start, stay `mkw.ini` values) and trigger strength
  (`MKW_PS5_TRIGGERS_STRENGTH` 0-1, live) ([ps5_triggers.c](../../runtime/platform/ps5_triggers.c)).
- Motion (Controls, T-040): motion controls (`MKW_MOTION`, on by default as on the desktop: the DualSense's gyro and
  accelerometer feed the game's own six-axis sensor for players 1-4, so its tilt steering and motion tricks work), gyro
  steering (`MKW_PS5_GYRO_STEER`, off by default: the pad's roll added to the left stick in races only, the stick taking
  over as it moves; 45 degrees is full lock), its sensitivity (`MKW_PS5_GYRO_SENS` 0.25-2.5) and dead zone
  (`MKW_PS5_GYRO_DEADZONE` 0-0.25), all live. Sensitivity scales gyro steering only: the game's own tilt steering gets
  the sensor as it is, as on the console. `MKW_PS5_GYRO_STEER=probe` (an `mkw.ini` setting) logs every pad's raw and
  converted reading twice a second, to check the axes on the console
  ([ps5_motion.c](../../runtime/input/ps5_motion.c), [ps5_motion_pad.c](../../runtime/input/ps5_motion_pad.c)).
- Light bar (Controls, T-042): `MKW_PS5_LIGHTBAR` Dynamic (default), Player colour or Off, live. Dynamic with one pad:
  Pit Stop's ice cyan while it is open, the player's colour in menus, a steady racing blue in races, the drift's charge
  as cyan blue, orange and purple (0.8, 2.0 and 3.8 s of R2 held with the stick out), a bright 0.4 s flash of that
  colour when R2 lets go of a charged drift, a 0.35 s crimson flash on a rumble spike (a shell, a wall; at most one per
  1.55 s, so off-road rumble does not strobe) and gold while L2 holds an item behind. With two or more pads each shows
  its player's colour (blue, red, green, pink), and one pad again goes back to dynamic. `probe` (an `mkw.ini` setting)
  steps player 1's bar through six colours for 0.8 s each at the start. Colours change from the light bar's own
  thread, only when they change and at most 29 times a second ([ps5_lightbar.c](../../runtime/platform/ps5_lightbar.c)).
- Trophies (All Settings > Trophies, and a General row; T-044): `MKW_TROPHIES` on by default on the PS5 (off on the
  desktop), at the next start. 18 trophies (Bronze to Platinum, one hidden), driven by events every game version shows
  (a race finished under its standings, a cup's ending, a rally, free roam, time trial, split screen, Pit Stop, a mod),
  saved in `<profile>/trophies.json`. Each unlock is a toast, at most one every 4 s, from the trophy engine's worker
  thread: the system's trophy toast (the cup glyph and the title, "Gold Trophy · description", the grade's badge named
  under `/user/data`; console-verified 09/12/2026) when the trophy companion payload
  runs (`uv run tools/ps5/trophy_companion.py send HOST`; a title process does not get libSceNotification itself: T-045,
  08/12/2026, its import stayed 0 and the first call crashed the title), else the kernel's text-only "Debug:" toast
  ("[Gold Trophy] Title" and the description; it ignores icons), and the overlay's notice line if that is refused
  too. The page shows the completion and each grade's count
  above the list, and each trophy's state, progress and unlock date; a hidden one says "Hidden trophy" until it
  unlocks. `probe` (an `mkw.ini` setting) pings the companion and, if it answers, sends five labelled toasts through it
  2 s after start, one per icon form (badge as a plain path, badge as `file://`, the system icons "trophy" and
  "download") and the system's trophy template; then one kernel toast; each return code logged, no file kept
  ([runtime/trophies](../../runtime/trophies/README.md), [mkw_trophies.c](../../runtime/core/boot/mkw_trophies.c),
  [pit_trophies.cpp](../../runtime/ui/menu/pit_trophies.cpp)).

## Mods

All settings → **Mods** (PS5 and desktop) has two parts ([pit_gb.cpp](../../runtime/ui/menu/pit_gb.cpp), worker and
checks in [runtime/gamebanana](../../runtime/gamebanana/README.md)):

- **Installed:** every folder of `<game>/mods`, on or off, loaded earlier or later, deleted behind a confirmation;
  works offline. A change rewrites `MKW_MODS` and asks for a restart.
- **Browse GameBanana:** Mario Kart World's mods on GameBanana, searched with the page's own keyboard, sorted by
  downloads, date or likes, and installed with live progress. On the PS5 it goes over the console's libSceHttp with
  TLS checked against the system's certificates; only GameBanana's own hosts are contacted. A file installs only
  when GameBanana's scan calls it clean, its MD5 matches and it holds RomFS files; code patches (`exefs/`, `.ips`,
  `.pchtxt`, `.nso`) are flagged as not loadable here.

## Save Backups

All settings → **Save Backups** (T-043, PS5 and desktop, offline) backs up the playing player's save and brings one
back, with no FTP or PC ([pit_saves.cpp](../../runtime/ui/menu/pit_saves.cpp), archive work in
[save_backup.c](../../runtime/core/base/save_backup.c)).

- The header line counts the backups in `<game>/backups` and their size. A staged restore shows as
  `Pending restore on next boot: <name>` with **Cancel Staged Restore**; the result of the last one (`ok <name>` or
  `failed <name>: <why>`, from `backups/.last-restore`) shows until the next staging.
- **Create Backup Now** writes `<player>-YYYYMMDD-HHMMSS.zip` (`-1`, `-2`... when the name is taken) on a worker
  thread: stored entries with CRC-32 into `<name>.zip.part`, read back whole, then renamed. A save being written
  (`fs_save_busy`, or any change counted by `fs_save_changes` while the copy ran) is waited for up to 5 s, then the
  toast says `Save in progress - try again in a moment`; no half backup is ever left. The folder's `players/`,
  `instance.lock`, `temp/` and `save-tx/work/` are left out.
- The list (newest first) shows each zip's date, file count and size; `pre-restore-*` snapshots are marked. A
  backup's screen offers **Restore on Next Boot** and **Delete Backup**, each behind a confirmation; a staged backup
  cannot be deleted until its restore is cancelled.
- Staging checks the whole archive first (every entry inflated and its CRC-32 compared; `..`, absolute, `\`, drive
  and `:` names, links, encryption, zip64, other methods and case-insensitive duplicates refused) and writes
  `backups/.pending-restore`. Nothing in the player's folder changes while the game runs: it keeps its save in
  memory and would write it back.
- The next start applies it in `rt_boot` before anything mounts the save: the archive is checked again, the current
  save becomes `pre-restore-YYYYMMDD-HHMMSS.zip` (the restore is undone by restoring that), the archive is unpacked
  into `<profile>.restoring/` and every file read back against its CRC-32, then the folder's entries move to
  `<profile>.old/`, a marker is written, and the new ones move in. Any failure before the marker leaves the save as
  it was; a start that stops after it finishes the moves at the next start. `.pending-restore` is cleared either way.
- Zips from the start screen's Tools page (`tools/prepare/saves.py`, deflated) list and restore here, and these open
  in any archiver.

## Acceptance checks

- On a game-free input test, cover opening with each chord button first, holding a button through a screen change,
  disconnecting during a hold, and closing with Cross or Circle held. The release must precede any guest action.
- Exercise the whole flow with a DualSense at 720p and 1080p. Change all three quick rows, enter every category, use
  shoulder shortcuts and back out from the last item in a scrolling list. Remap a face button, cancel a second
  capture, cancel Quit, and resume with a single confirm from a fresh open.
- Check that a live change takes effect, a restart-only change is saved and marked, and an environment override
  cannot be changed. Relaunch to verify persistence on PS5. Use the existing `MKW_MENU_TEST` screenshot hook to
  check row clamping and text at representative resolutions.
