# runtime/platform

| File | What it is |
|---|---|
| `platform.h` | The operating system interface the rest of the runtime uses |
| `plat_jmp.h`, `win32_jmp.c` | Windows: our own `plat_setjmp` / `plat_longjmp` (upstream mkw-recomp's, 27dd4f0f), with which `plat_guard_run` (win32_mem.c) leaves a plugin's faulted callback: ucrtbase's `longjmp` fast-failed with 0xC0000409/0xD on some Windows 11 machines, and ours pops the CET shadow stack itself. Linux and PS5 use `sigsetjmp` (`fault_guard.c`) |
| `linux.c`, `linux_int.h` | Linux: threads, preemption through signals, fibers; the header is what the `linux_*.c` parts share |
| `linux_sync.c` | Linux: clock, locks and condition variables on futex |
| `linux_fs.c` | Linux: files and file system (atomic write, rename without replace) |
| `linux_mem.c` | Linux: virtual memory, write watching with userfaultfd (Linux 6.7+), fault handler; `plat_mem_poke` writes through the protection via `/proc/self/mem` |
| `linux_sys.c` | Linux: process, local IPC (Unix sockets), desktop, libraries, machine load (CPU, temperature, GPU) and desktop shortcut |
| `win32.c`, `win32_int.h` | Windows: threads, preemption (SuspendThread), fibers, clock, locks; the header is what the `win32_*.c` parts share |
| `win32_fs.c` | Windows: files and file system (UTF-16 paths) |
| `win32_mem.c` | Windows: virtual memory and write watching (`MEM_WRITE_WATCH`) |
| `win32_sys.c` | Windows: process, local IPC (named pipes), desktop and libraries |
| `win32_load.c` | Windows: machine load (CPU, PDH for temperature and GPU) and desktop shortcut |
| `ps5_memory.c`, `ps5_memory.h` | PS5: CPU-only direct backing for one owned 64 KiB block, used by the native smoke probe; the guest's 2 MiB slabs and high-zone placement, and `MKW_DMEM_BESTFIT`'s table of free areas (smallest that fits first) |
| `ps5_mixed.c`, `ps5_mixed.h` | PS5 prototype: 4 KiB guest permissions within one owned backing block, exercised by the native smoke title and synthetic host test |
| `ps5_guest_span.c`, `ps5_guest_span.h` | Game-free prototype for checked host access and mapping quiescence across two adjacent PS5 backing blocks |
| `ps5_guest_memory.c`, `ps5_guest_memory.h` | PS5 loader platform memory: exact high144 reservations, sparse direct backing, checked reads and shutdown; `MKW_PACK`'s packing of cold frozen units (zstd, `plat_mem_pack`) and their unpacking when backed again |
| `ps5_loader_io.c` | PS5 loader file reads, paths, clock and shell exit (which first releases the adaptive triggers) |
| `ps5_recv.c`, `ps5_recv.h` | PS5 placeholder TCP receiver (`PIT1` on port 19913), strict path validation under `/app0`, SHA-256 atomic file writes, large files the builder uploads by FTP checked and put in place (`PIT1A`), `.pitstop-manifest.tsv` delta checks, console IP query (`sceNetCtlGetInfo`), and after a clean ProsperoStore update the game files, saves and `mkw.ini` moved back from `prosperostore/previous/PPSA99193` (`ps5_store_restore`); where the game is (`ps5_game_dir`: the title folder, `pitstop-game-dirs.txt`'s folders) and its RomFS (`ps5_game_romfs`: the package `pitstop-romfs.txt` names, `romfs.nup`, `romfs/`) |
| `ps5_mutex.c` | PS5 loader reader and writer locks over pthreads |
| `ps5_memcmp.c`, `memcmp_avx2.h` | PS5: `memcmp` with AVX2 for the whole title, RADV included (`MKW_PS5_MEMCMP` 0/1/ab; the final link wraps the name, so the console's stays callable), and the boot's timing of both; the header is the pure part |
| `ps5_threads.c`, `ps5_fiber.c`, `fiber_x86.h` | PS5 host threads, CPU timing, and System V fibers |
| `ps5_sys.c` | PS5 POSIX file writes, system/load stubs, zstd tracer no-ops, and the title heap's stats, trim and segment size (`plat_heap_guard`, `MKW_HEAP_GRAIN`) |
| `heap_grain.h` | `MKW_HEAP_GRAIN`'s policy: the PS5 title heap's segment size from the largest free area of direct memory (pure, checked by `tests/ps5/test_ps5_heap_grain.py`) |
| `ps5_heap_pieces.c` | PS5 (`MKW_HEAP_PIECES`): a title heap block that no single free area of direct memory holds is mapped from several, side by side; the final link wraps the SDK's `ps5p_heap_map` and `ps5p_heap_unmap` |
| `ps5_audio.c`, `ps5_audio.h` | PS5 sound output for the mixer (`audio/audio_mixer.c`): one AudioOut port, stereo or 8 channels (5.1 with `MKW_AUDIO_CHANNELS=6`, falling back to stereo), fed by its own thread |
| `ps5_haptics.c`, `ps5_haptics.h` | PS5 DualSense haptics from the game's HD rumble (`MKW_PS5_HAPTICS`): a vibration AudioOut port, both bands per side synthesised into the actuators, falling back to the two-motor rumble |
| `ps5_triggers.c`, `ps5_triggers.h` | PS5 DualSense adaptive triggers for players 1-4 (`MKW_PS5_TRIGGERS` 0/1/always/probe, `MKW_PS5_TRIGGERS_STRENGTH`): in races R2 breaks where the hop starts and tightens with the drift's steering, L2 breaks where an item fires; OFF in menus, Pit Stop, on disconnect and at exit. Fed by `input/input.c`'s pad poll (atomic stores), sent from its own thread only when a pad's block changes, at most every 33 ms (OFF at once); a pad that refuses is left alone |
| `ps5_lightbar.c`, `ps5_lightbar.h` | PS5 DualSense light bar for players 1-4 (`MKW_PS5_LIGHTBAR` dynamic/player/off/probe, live). Dynamic, with one pad: Pit Stop's cyan, the player's colour in menus, racing blue in races, the drift's charge as cyan blue, orange and purple (0.8, 2.0 and 3.8 s), a bright flash on the boost, a crimson flash on a rumble spike (guarded against strobing), gold while holding an item; two or more pads each show their player's colour. Fed by `input/input.c`'s pad poll and `sdk/ov/ov_input.c`'s vibration (atomic stores), sent from its own thread only when a colour changes, at most every 34 ms (flashes and overrides at once); back to the players' colours at exit |
| `ps5_audio.c`, `ps5_audio.h` | PS5 sound output for the mixer (`audio/audio_mixer.c`): one AudioOut port, stereo or 8 channels (5.1 with `MKW_AUDIO_CHANNELS=6`, falling back to stereo), fed by its own thread; while the pads' taps are set it pushes each grain it played, as mono, into their lock-free rings (`ps5_audio_tap_set`) |
| `ps5_haptics.c`, `ps5_haptics.h` | PS5 DualSense haptics from the game's HD rumble (`MKW_PS5_HAPTICS`, `MKW_PS5_HAPTICS_GAIN`) for players 1-4: a vibration AudioOut port per signed-in user's pad, both bands per side synthesised into the actuators, each pad falling back to the two-motor rumble on its own; the game thread's values go through a sequence-locked slot (no lock). `MKW_PS5_HAPTICS_AUDIO` blends the game sound's 30-180 Hz band in as a tactile texture |
| `ps5_lifecycle.c`, `ps5_lifecycle.h` | PS5 Home, Control Center and Rest Mode (`MKW_PS5_SUSPEND` 1/passive/probe/0): a thread polls `libSceSystemService` every 33 ms (status, events; suspend notices asked at the start). Out of focus the game is held as by the Switch's HOME (`gfx_window_system_hold`), the pads calm and the output silent; an announced suspend writes `mkw.ini` and the save, quiesces the GPU queues (queue lock kept, fences, 1.5 s bound) and declares ready; ON_RESUME, a 2 s clock gap or 3 s without a suspend give everything back and bump `plat_life_resume_gen`. The state machine is pure C (`tests/runtime/test_ps5_lifecycle.py`), the ABI blocks' sizes checked by `_Static_assert` |
| `ps5_pad_speaker.c`, `ps5_pad_speaker.h` | PS5 DualSense speaker (`MKW_PS5_PAD_SPEAKER` 0/1/tv/probe, `MKW_PS5_PAD_SPEAKER_VOL`): a PADSPK (4) S16 mono AudioOut port per pad on a below-normal thread, playing Pit Stop's open and close chimes and, with `tv`, the TV mix's mid and centre band-passed to 400 Hz-8 kHz (music included: the game gives one mix) |
| `ps5_pad_dsp.h` | The pads' signal pieces, host-testable: the SPSC ring from the sound output thread, RBJ biquads, the tactile and speaker bands, the soft clipper, the chime and the copy of the template's player-to-user table |
| `fault_guard.c` | Linux and PS5: `plat_mem_copy_guarded`, a copy that returns 0 when it faults instead of running the fault hooks, for copies made with a platform lock held (the PS5's `plat_mem_read`, which hung run 25 against the early-read watch) It also emulates one faulting load or memory-operand `cmp` or `test` for the sibling-page read path (checked against the CPU by `tools/test/fault_emulate.c`) |
| `sigsample.c` | Linux and PS5: the runtime's threads in a registry; each one's CPU time read on the thread itself through SIGPROF (the PS5's `pthread_getcpuclockid` answers with the caller's clock), and the sampler thread of the profiler (`core/diag/prof_posix.c`) |
| `common.c`, `fp_x86.h` | Common parts, including absolute high-resolution pacing deadlines, the lifecycle's paused flag and resume generation (`plat_life_paused`, `plat_life_resume_gen`: 0 except on the PS5), and x86 floating point control |
| `prot_watch.c`, `prot_watch.h` | Page-protection write watch shared by PS5 (16 KiB native pages) and Linux (`MKW_PROT_WATCH=1`, 4 KiB pages) |
| `mkw.rc`, `mkw.manifest` | `mkw.exe`'s manifest (UTF-8 code page, from totk-pc-recomp); `build.py --target windows` |

The mixed-page prototype commits and decommits one 4 KiB guest page at a time. It keeps the native 64 KiB mapping
until the last guest page is decommitted. Each newly committed page reads zero, including when its neighbors retain
their bytes. A uniform 16 KiB group can use native protection. A mixed group stays writable in the native mapping
and the inline check validates the guest permission of every page the access touches.
If the first commit fails and cleanup leaves native backing behind, release the block before trying another commit.

The prototype runs in the game-free smoke title and host test. Mapping and permission changes require all accesses to the block to
be quiescent, including any access that already passed the check. A raw pointer dereference bypasses the check,
including pointers used by SDK, file, and GPU paths. The test does not implement those paths, a guest fault handler,
or write-watch.

The guest-span prototype checks every guest page before returning a pinned pointer or copying bytes. A mapping change
blocks new pins and drains existing pins on its own 64 KiB block. A deferred copy-out checks the current permissions,
the destination block generation, and the span lifetime. Destroying the span expires all its tickets, including after
reinitialization at the same address. A decommit attempt invalidates tickets for its entire block. Committing a
reserved page and changing permissions preserve existing backing identity. The synthetic Linux test exercises
pthread synchronization for synchronous host access and deferred copy-out.

The loader backend reserves native-aligned windows and records only the 64 KiB units it touches. Guest commits,
decommits, and permissions have 4 KiB granularity. A decommit that loses the exact reservation leaves a hole that
the backend excludes from future fixed maps and shutdown. It retains the subrange boundaries after reuse so
shutdown can unmap owned spans separately. Failed SDK batch operations report failure and preserve the states
actually reached before the failure. The loader stops on that result.

Host-owned allocations use native pages. Checked reads hold the memory lock through the copy, while the loader's
direct module writes rely on single-threaded execution before sealing. `plat_mem_peek` follows the same read
permissions. Protected `plat_mem_poke` is unavailable. Write tracking (`plat_mem_written`, shared via `prot_watch.c`)
protects queried committed RW pages read-only at the 16 KiB native granularity and reports written 4 KiB subpages;
`plat_mem_populated` reports committed 64 KiB backing units. The build requires the loader-only gate until translated
access leases, host pointer lifetimes, and GPU-visible mappings are integrated.
