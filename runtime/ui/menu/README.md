# runtime/ui/menu

Pit Stop is the in-game menu (F1 or Start+Back). It shares setting definitions, Roboto and remapping with the start screen.

| File | What it is |
|---|---|
| `menu.cpp`, `menu.h` | Menu core: ImGui state, event queue, controller navigation, Vulkan back end and pages; no window system. On the PS5 opening and closing asks the controller speaker for its chime |
| `menu_notice.cpp`, `menu_notice.h` | `menu_notice`: a timed line at the top of the picture, menu open or not (missing controllers) |
| `text_entry.cpp`, `text_entry.h` | The number pad of a software keyboard request for a number or a code (`sdk/swkbd/swkbd_sdl.c`): drawn in the overlay, worked with a controller, the mouse or the keys; `MKW_KEYPAD_TEST=<frame>` opens one to try it |
| `menu_sdl.cpp` | Event adapter for the SDL3 window |
| `settings_tabs.cpp`, `settings_tabs.h` | The settings tabs (bar and rows of each tab), shared by the menu and the start screen; the Controls tab starts with each player's controller and its battery while the game runs; on the PS5 it has the DualSense rows (haptics, their strength, sound-coupled haptics, controller speaker and its volume) |
| `menu_look.cpp`, `menu_look.h` | Colours and sizes of the menu, and the fonts it shares with the start screen (embedded Roboto) |
| `option_rows.cpp`, `option_rows.h` | Two-pane settings pages (and `opt_pit_row`: a Pit Stop row of a value that is no setting, with heading and paragraph rows, for `pit_mods.cpp`): rows of the `cfg.h` table on the left, description on the right (from SavageWindRecomp, MIT); their colours are the menu's unless a caller passes its own (`opt_look`); Pit Stop's focus and scrolling rows |
| `net_page.cpp`, `net_page.h` | The Multiplayer tab: local wireless settings, status, invite code (copy, paste on desktop), players (ping, kick), close the room, the lobby's public rooms (`runtime/net/net_ui.h`) |
| `binds_page.cpp`, `binds_page.h` | Remapping rows of the controls tab (`input_map.h`, `MKW_BIND_*` lines) |
| `perf_lows.c`, `perf_lows.h` | The 1 % and 0.1 % lows of the last 1000 game frames on the performance overlay's FPS line (idea from MKW-THWOMP, MIT) |
| `id_check.cpp`, `id_check.h` | ImGui ID conflicts written to `mkw.log` (window and page) instead of ImGui's red popup, for the menu and the start screen |
| `pit_stop.cpp`, `pit_stop.h` | Pit Stop layout, physical-button navigation, settings categories and modal screens; All Settings also lists the mods' pages (`pit_mods.cpp`) |
| `pit_mods.cpp`, `pit_mods.h` | The mods' pages in Pit Stop: what their plugins registered through the `ui` extension (`plugin/ui_ext.c`, `ui/shell/registry`) drawn with Pit Stop's rows. Their overlay tabs and Options pages on All Settings; a stack of screens (a page's sidebar entries, a page or entry built into descriptors every frame, a list item's actions), each with its own cursor; sections as headings the cursor passes over, paragraphs whole in the description pane, toggles, choices and ranges on left / right, the rest on A, the player's input back to the plugin by id; a mod's questions over its pages; a page a mod asks for opens the menu on it; toasts and the notice of a mod whose page faulted on the notice line; an on-screen keyboard of its own for text rows (pad, mouse and the PC's keyboard), which keeps to the row's rules (`MKW_INPUT_NAME`, `CODE`, `DIGITS`, `PASSWORD`). Images and canvases are left out (no plugin textures yet). Test: `MKW_MODS=<mod> build/mkw --probe-ui` lists what it will show |
| `boot_screen.cpp`, `boot_screen.h` | Boot screen: a Pit Stop styled loading page (game code, shaders, RomFS index count, starting the game) from `rt_boot` until the game's first present; on by default on PS5 (`MKW_BOOT_SCREEN`) |
| `ps5_build_ui.cpp`, `ps5_build_ui.h` | "Build on this PS5" in the placeholder: a controller-driven folder picker over the console's storage (folders holding the game show its version), a confirmation (free space, a USB dump must stay connected), the build on a thread (`ps5build/`, through `ps5_build_engine`) with its step, progress and log, cancel, and the result. Offered only when the builder and its kit are in the title |
| `ps5_placeholder.cpp`, `ps5_placeholder.h` | PS5 game-free placeholder / missing-game-files screen (console IP, expected runtime version, `PIT1` receive progress bar) |
