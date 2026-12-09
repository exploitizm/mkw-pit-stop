# runtime/input

| File | What it is |
|---|---|
| `input.c`, `input.h`, `input_map.*` | Controller state, remapping and physical input for Pit Stop; one gamepad per player for multiplayer (`MKW_PAD_P2=1` assigns the first gamepad to player 2 for keyboard + controller play; `MKW_VIRTUAL_PADS=N` adds N virtual SDL gamepads; `MKW_KEYBOARD_PLAYER=own`: the keyboard alone is player 1); each pad shows its controller number (SDL player index and LED, the DualSense light bar on the PS5: blue, red, green, pink); tracks the last device for button icons; on the PS5 each pad poll hands the triggers and the left stick to `platform/ps5_triggers.c` and, with the player's colour, to `platform/ps5_lightbar.c`, which then owns the light bar |
| `input_power.c` | Each player's controller battery (discussion #516): SDL's power state, a Switch 2 controller's voltage band from `switch2.c`, or on Linux an xone Xbox pad's sysfs level band (`linux_power.c`); the text the menu and the start screen show, and a thread that puts up a notice once when a battery drops to 15 %. Test: `MKW_BATTERY_TEST=<percent>` puts every gamepad on battery at that level (with `MKW_VIRTUAL_PADS=N`) |
| `linux_power.*` | Linux only (not built on Windows): Xbox pads on the xone driver, whose battery SDL leaves UNKNOWN, read from `/sys/class/power_supply` (level band only, shown as High/Medium/Low; matched by Xbox order, other makes in earlier slots shift no index); checked by `tests/runtime/test_power.py` |
| `input_script.*` | Button script (`MKW_INPUT_SCRIPT`; a `p<N> ` prefix presses for player N, also through `ctl press`; paused while an `MKW_SEQ_HOLD` phase lasts; a `<phase>+<ticks> BUTTON` line counts from the start of that phase, with `MKW_SEQ_WATCH=1`); the A button of `MKW_SKIP_MOVIES` (`core/hacks/skip.c`) and `MKW_CTL` presses |
| `input_sdl.*`, `input_wsys.h` | SDL3 back end |
| `ps5_input.c`, `ps5_input.h` | SDL-free adapter from raw DualSense axes and physical buttons to the runtime's binding tables and stick conventions. `MKW_PAD_LAYOUT=auto` is the Switch layout by position (circle A, cross B), as in OcarinaPS5; `xbox` gives cross A |
| `ps5_wsys.c` | PS5 keyboard and mouse stubs for `input_wsys.h` |
| `ps5_motion.c`, `ps5_motion.h` | The DualSense's six-axis sensor without console calls: libScePad's reading (`ScePadData` offsets) to the Switch controller frame, the accelerometer's sign found from still samples, the gyro rest bias learnt from whole still seconds, a tilt estimate, and the direct gyro steering value and its mix with the stick (`MKW_PS5_GYRO_STEER`, `_SENS`, `_DEADZONE`); checked by `tests/runtime/test_ps5_motion.py` |
| `ps5_motion_pad.c` | Its console thread: every report of each signed-in player's pad, taken from the game's own `scePadRead` by `ps5_pad_read_tap` (the template's pad poll is compiled to call it; a second reader would empty the game's queue), motion sensor on per handle, calibrated, into that player's `motion_player()`; keeps each player's steering for `input.c`, which adds it to the left stick in races (`race_scene_on`); `MKW_PS5_GYRO_STEER=probe` logs the axes |
| `motion_fusion.c` | Gyro and accelerometer: each player's sensor fusion, fed by `input.c`'s motion thread on the desktop and `ps5_motion_pad.c` on the PS5 |
| `wheel.c` | Racing wheels SDL has no gamepad mapping for (#488, MOZA R3/R5): a mapping by position (wheel axis to the left stick, first buttons to A, B, X, Y, shoulders, Minus, Plus, first hat to the D-pad; pedals unmapped), and `gamecontrollerdb.txt` from the game folder; for the game and the launcher |
| `dsu.c`, `dsu.h` | Cemuhook / DSU (DualShock UDP) motion client (`MKW_DSU`, off by default; `MKW_DSU_SERVER`, `MKW_DSU_SLOT`): a DSU server's gyro and accelerometer for a gamepad whose driver gives none, such as an XInput pad (#435) |
| `switch2_proto.h` | The Switch 2 controllers' Bluetooth LE protocol (Pro Controller 2, Joy-Con 2: GATT ids, handshake, reports, stick calibration, rumble, pairing), from seedds/mkw-neo (MIT) with our button bits; checked by `tests/runtime/test_switch2.py` |
| `switch2.h`, `switch2.c` | Switch 2 controllers over Bluetooth LE (`MKW_SWITCH2`, off by default; SDL has them over USB only): the session on top of a transport (identity, pairing, calibration, features, player lights, rumble), each pad a virtual SDL gamepad with its gyro, so players, layout and rumble work as for any gamepad |
| `linux_switch2.c` | Its Linux transport: BlueZ over the system D-Bus, libdbus-1 loaded at run time; `MKW_SWITCH2=2` logs each advertising device once |
| `switch2_win.c` | Its Windows transport: WinRT through its C ABI (advertisement watcher, `BluetoothLEDevice`, GATT), its events queued for the transport's thread; `MKW_SWITCH2=2` as on Linux |

Default keyboard (`input_map.c`, changeable in the `.ini`):

| Key | Button | In MKW |
|---|---|---|
| WASD | left stick | steering, menus |
| Mouse, arrows | right stick | camera; world map zoom |
| Space, Enter, E | A | accelerate, accept |
| Left Shift, Backspace | B | brake, back |
| F, X | ZR | drift |
| R | R | drift |
| Q | L | item |
| Z, right click | ZL | item |
| Left click | Y | |
| V | X | |
| 1-4 | D-pad | |
| Tab | + | pause |
| M | − | |
