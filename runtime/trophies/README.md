# runtime/trophies

A trophy system any port can embed: a declarative catalogue, unlocks and progress from any thread, an auto-Platinum,
a JSON save written atomically, and a notification backend called on a worker thread. Plain C11 with libc and
pthreads (Win32 threads on Windows); nothing in this folder includes a header from outside it or knows the game.
Mario Kart World's catalogue and triggers are in [core/boot/mkw_trophies.c](../core/boot/mkw_trophies.c), its viewer
in [ui/menu/pit_trophies.cpp](../ui/menu/pit_trophies.cpp). MIT, like the rest of the runtime; written for this
project, with no code from any trophy project (RecompTrophy is GPL-3.0: not used).

| File | What it is |
|---|---|
| `trophy_types.h` | `TrophyGrade`, `TrophyDef` (stable id, grade, title, description, target, hidden and Platinum flags, icon), `TrophySet`, `TrophyState`, `TrophySummary`, the `TrophyNotifyFn` backend type |
| `trophy_engine.c`, `trophy_engine.h` | The engine. Calls are atomics only (an unlocked trophy costs one relaxed load: no lock, no allocation, no system call); unlocks are numbered as they happen and one worker thread stamps their time, delivers them in that order `spacing_ms` apart (4 s by default) and writes the file: at once after an unlock, after `save_debounce_ms` of quiet for progress alone. The last trophy without the Platinum flag unlocks the Platinum, notified last. Snapshot queries for a viewer. Optional host hooks: its own thread spawner and logger |
| `trophy_store.c`, `trophy_store.h` | The save file: a JSON reader of its own (no library, depth-limited, 1 MiB at most) and a writer to `<path>.part`, flushed and renamed over the file. `schema` 1; unknown keys skipped at every level; an unknown trophy id (a newer catalogue's) kept as its text and written back; another game's `game_id`, a corrupt or a truncated file is moved to `<path>.bad` and the engine starts clean |
| `trophy_icons.c`, `trophy_icons.h` | Grade badges drawn in code (a white cup on a disc of the grade's colour, 4x4 supersampled) and written as PNG with stored deflate blocks, so no image ships and no zlib is needed; grade names and labels |
| `ps5_trophy_notify.c`, `ps5_trophy_notify.h` | The PS5 backend. It builds the system toast's JSON for libSceNotification's `sceNotificationSend(0xFE, logged, JSON)` (the trophy's title, "Gold Trophy · description" under it, the grade's badge as a `"Url"` icon or a system icon by name, strings escaped here) and hands it to the process that can post it: this one when built with `PS5_TROPHY_RICH`, else the trophy companion payload on 127.0.0.1 (`tools/ps5/trophy_companion.c`, `companion_port`), because a title process does not get libSceNotification (console, 08/12/2026: the import stayed 0 and the first call crashed; the SDK's packaging refuses such an import, weak or not). A refusal is logged once with its code and latches to libkernel's `sceKernelSendNotificationRequest` (the 3,120-byte request, layout from the public ABI, `_Static_assert`ed; retail firmware shows it as a text-only "Debug:" toast); no companion listening is not a refusal: that trophy takes the kernel's toast and the next tries again (the change logged). The overlay fallback only when the kernel refuses too. Badges are written under `/data` (the system UI cannot read the title's `/app0`) and named in the toast by `icon_url_dir`, the system UI's name for the same folder (`/user/data/...`: a `/data` URL showed a broken-image placeholder, console 09/12/2026). `look` picks the template: the system's general toast or its trophy toast (`InteractiveToastTrophy`, the cup glyph before the name; console-verified with the badges through the companion, 09/12/2026). The probe's five labelled toasts, one per icon form and the system's trophy template (unverified). The desktop builds leave out every `ps5_*.c` |

## Embedding it in another port

```c
#include "trophy_engine.h"

static const TrophyDef defs[] = {
    {"first_win", TROPHY_BRONZE, "First Win", "Win a match.", 1, 0, NULL},
    {"wins_50", TROPHY_GOLD, "Veteran", "Win 50 matches.", 50, 0, NULL},
    {"platinum", TROPHY_PLATINUM, "Master", "Earn every other trophy.", 1, TROPHY_FLAG_PLATINUM, NULL},
};
static const TrophySet set = {"MYGAME01", "My Game", defs, 3};

trophy_engine_init(&set, "save/trophies.json", my_notify, NULL);   // at start (my_notify: a TrophyNotifyFn, or NULL)
trophy_unlock("first_win");                                         // from any hook, any thread
trophy_progress("wins_50", 1);
trophy_engine_shutdown();                                           // at exit: the last progress written
```

Compile the four `.c` files (the PS5 one only for the PS5) with this folder on the include path. On the PS5 pass
`ps5_trophy_notify` as the backend after `ps5_trophy_notify_setup` (a badge folder under `/data`). A port with its own
thread rules gives `trophy_engine_set_host` its spawner. A later backend (the system's own trophy application, say)
is another `TrophyNotifyFn` over the same engine and file.

## Tests

`uv run --with pytest pytest tests/runtime/test_trophies.py` builds this folder alone with the harness
(`tests/runtime/t_trophies.c`) under ASan+UBSan and under TSan, and five broken copies that must fail.
