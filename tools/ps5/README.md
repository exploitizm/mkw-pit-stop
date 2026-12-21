# PS5 Vulkan smoke title

The game-free `MKW PS5 Smoke` title clears the screen blue for 240 frames at 60 Hz. Its kernel log reports the Vulkan
device and queue capabilities used by MKW and virtual address reservations attempted after the swapchain initializes.
The title tries each layout as a group, holding every exact reservation until the rest of that layout has been tried.
The desktop trial uses its first runtime addresses and requests each range whole. The candidate uses the shared
experimental `ps5-smoke` profile from `recomp/layout.py` with a stack and heap block at 16 GiB and an alias region at
32 GiB. An alternate uses the same fixed windows, with the stack and heap at 32 GiB and the alias at 64 GiB. Both
layouts are tried whole and in pieces at the same addresses. The segmented trial tries the 14 GiB stack and heap
as 4, 4, 4, and 2 GiB and the 64 GiB alias as four 16 GiB pieces. The alias survey uses the range and piece size
documented by Hookshot. [Hookshot's PS5 reservation design](https://github.com/mihawk-99/PS5_Hookshot/blob/a3551c60e425f72461ab771ba39d987ec968ef8d/host/ps5/win32_ps5.c#L76-L94)

The `low36 whole` and `low36 segmented` trials use the `ps5-low36` profile. Both succeeded on the console with
stack and heap at 36–50 GiB and the alias at 64–128 GiB while holding the fixed ranges at 160 GiB.

On the PS5 the probe uses the SDK reservation call with flags zero. The previous console trial's exclusive
`mmap` call replaced the probe's own test mapping. The exclusive comparison runs only in the Linux host reference
build and only after a collision returns `EEXIST` and preserves the probe's marker.

| File | Purpose |
| --- | --- |
| `build_smoke.py` | Generates the standalone title and builds it through the pinned Vulkan Template |
| `build_radv.py` | Applies `tools/ps5/ps5_mesa-*.patch` (below) in name order to the pinned `PS5_Mesa` (`build_smoke.py` `MESA`; their SHA-256 goes into the archive's provenance, so a changed patch rebuilds it), rebuilds `libvulkan_radeon.ps5.a` when missing or stale, and records the archive and patch SHA-256 in `PROVENANCE.txt` |
| `build_clang_ps5.py` | Probe toward building on the console: cross-builds clang and lld 21.1.8 (the PC lift's version) to run on the PS5, with the payload SDK's CMake toolchain, after checking the release tarball's SHA-256 and applying `tools/ps5/ps5_llvm-*.patch` (below); stripped ELFs named as they are run land in `build/ps5-clang/dist` (docs/ps5/on-console-build.md). `--sdk DIR`, `--jobs N` |
| `build_clang_bench.py` | Builds the game-free **Pit Stop Clang Bench** title (`PPSA99194`, 1 GiB flexible memory, the kernel's maximum): `clang_bench.cpp` plus clang's frontend libraries from `build_clang_ps5.py`, linked and signed by the template's `link-title.sh`. Also writes `bench/jobs.txt` (cc1 command lines for the probe files, console paths, without `-disable-free`). `--jobs-only`; `--program rlift` builds the same title around `rlift_title.c`, `--program ps5build` around `ps5build_title.c` with clang and lld, `--program shaderc --list LIST` around `shaderc_check.c` (and packs the GLSL into `shaderc/pack.bin`) |
| `clang_bench.cpp` | The bench title's program: runs each compile in-process on worker threads (what `cc1_main` does, minus `-disable-free`'s deliberate leak), runs of 1..N threads from `/data/clangprobe/bench/jobs.txt`; prints its CPU mask, each job's time and each run's wall time to `result.txt` and klog. A title gets CPUs 0-12; a payload only the system's five (docs/ps5/on-console-build.md) |
| `ps5build_title.c` | The bench title's console-build program (`build_clang_bench.py --program ps5build`): runs [ps5build/](../../ps5build/README.md) on the console's ExeFS with the kit in `/data/clangprobe/ps5build/kit`, writes `out/eboot.bin` and a log with timings and the eboot's FNV-1a hash (`result.txt`) |
| `rlift_title.c` | The bench title's other program (`build_clang_bench.py --program rlift`): runs `rlift gen` (rlift/gen.c) on the console's own ExeFS with the arguments in `/data/clangprobe/rlift/args.txt`, then writes an FNV-1a hash of every output file to `result.txt`, to compare with a PC generation without copying it back |
| `build_shaderc_ps5.py` | Builds shaderc (glslc's library) from the source tags the builder's pinned glslc was built from (shaderc 2026.4, glslang 16.6.0, SPIRV-Tools 2026.4, SHA-256 checked), as one static `libshaderc_combined.a` for the PC and one for a PS5 title, for the shader step of a build on the console |
| `shaderc_check.c` | Compiles GLSL to SPIR-V through that library on N threads (Vulkan 1.3, `-O`, as `tools/shaders/translate.py`) and prints an FNV-1a hash per program, from a list or a one-file pack; built into the bench title (`--program shaderc`) it reads `/data/clangprobe/shaderc/pack.bin`. Proves the console's SPIR-V equals the PC's |
| `clang_bench_stubs.c` | libc functions LLVM links that a title's `libc.prx` does not export (`getpwnam_r`, `sbrk`, `strsignal`, `isatty`, `mkstemp`, ...): "not available" stubs, working ones where LLVM may call them |
| `build_game.py` | Cross-builds the real runtime for the **Mario Kart World: Pit Stop** (`PPSA99193`) title and reports unresolved imports. `--pgo-use FILE`: the generated C with a profile from a PC `build.py --pgo-gen` run (objects in `game-objects/lift-pgo`; sums up clang's warnings about functions out of date or without data). `--gen-opt O2`: the generated C at `-O2` (`lift-O2`, `lift-pgo-O2`). The runtime's own: `--pgo-gen-runtime` instruments it for a profile taken on the console (compiler-rt's buffer writer built from `build/pgo/src/compiler-rt-21.1.8.src`), `--pgo-use-runtime FILE` compiles it with that profile (default `build/pgo/rt.profdata` when it exists, `none` for none), `--lto thin` (the default; `off`) makes it ThinLTO bitcode compiled in the relocatable links (objects in `game-objects/rt-gen`, `rt-pgo`, `rt-lto`, `rt-pgo-lto`). The generated C omits frame pointers; `--gen-frame-pointers` keeps them, for a profile. `--ext DIR`: links an extension in (`docs/project/extensions.md`); the console loads no `MKW_EXT` libraries. `--plugin DIR`: a plugin linked into the title (`runtime/plugin`, `tools/build/plugin_glue.py`), repeatable. `--spirv DIR`: the translator's folder packaged as `spirv.nup` (written again only when its files change); the PC setup's `spirv/shaders.pack` and `pipeline-pairs.bin` are taken out of the package, since on the console they make the boot load every shader (out of memory, T-037), and `pipeline-keys.bin` stays the console's own |
| `build_libvpx.py` | Cross-builds libvpx 1.14.1 for the title with its SIMD code (SSE2 to AVX2, picked at run time) into `build/ps5-stack/deps/libvpx`, where `prepare_ps5.py` and `release_ps5.py` take it: the C-only build decoded the 2560x1440 movies at 23 ms a frame and the game paused their music to keep up (fly-by music cuts); this one takes about 5 ms. Needs the payload SDK `build_game.py` sets up, `nasm` and GNU make |
| `deploy.py` | Uploads the built smoke title (or the game with `--game`), verifies it by SHA-256, publishes it over FTP, and refreshes ShadowMountPlus's registered copy of `param.json` and `icon0.png` in `/user/app/<title>/sce_sys` when there is one |
| `release_ps5.py` | Packs the game-free PS5 placeholder title zip (`mkw-pit-stop-<version>-ps5-placeholder-PPSA99193.zip`; with **Build on this PS5** in it by default, made by `ps5build/placeholder.py --release`, or without it under `--no-console-builder`), Linux and Windows self-contained builder packages (`setup/ps5-bundle/` with `zig`, precompiled `app_crt.o`/stubs/`ps5-native-tool[.exe]`/RADV/SDK `.so`s), `SHA256SUMS` and release notes; stamps `contentVersion` from `--version` (0.2.1 is `01.002.001`, `content_version`) into the placeholder's and the builder's `param.json`, so ProsperoStore can see an update; refuses any asset that holds generated game code, `.spv`, NSOs, RomFS files or lifted symbol names, and a runtime object not built with runtime PGO and ThinLTO (`runtime-build.json`; `--allow-plain-runtime`) |
| `release_verify.py` | Qualifies and stages a release ([docs/ps5/release-plan.md](../../docs/ps5/release-plan.md)): offline preflight, a SHA-256-checked backup of the console's saves, mods and `mkw.ini`, per game version (all three for X.Y.0, the newest for a patch) a scoped file-by-file clean, a fresh `prepare_ps5.py` build, an FTP deploy and a cold boot plus a 2-rally Knockout Tour (`bench.py`), the 2 % gate against `docs/ps5/release-baselines.json`, the console restored and verified, `release_ps5.py` and `RELEASE_SUMMARY_<version>.md`. Needs `--yes-console` for the console; never tags or publishes. `uv run tools/ps5/release_verify.py --version X.Y.Z [--dry-run] [--host IP --yes-console] [--stage ...]` |
| `release_notices.py` | The release's licence notices (`LEGAL.txt`, `licenses/` with each part's licence, copyright, texts and source revision) and `source/*.tar.gz`, the source of every part at the revision built: the PS5 parts link GPL-3.0-or-later code (the payload SDK fork's platform layer, PS5_Vulkan's start-up), so the placeholder and `ps5-bundle/` are GPL-3.0-or-later as a whole; `parts(console_builder=True)` adds clang/lld and shaderc, which the placeholder with the console builder links |
| `LICENSE-llvm.TXT` | LLVM's licence (Apache-2.0 WITH LLVM-exception) for the libc++, libc++abi, libunwind and compiler-rt builtins the PS5 eboot links, from llvm-project at `llvmorg-21.1.8`: `release_notices.py` puts it into a release's `licenses/` (no checkout on disk holds it) |
| `prepare_ps5.py` | Player-side cross-platform (Linux & Windows) PC builder: checks a Mario Kart World dump folder or `.nup` file (`nup_reader.py`) and builds its version (1.8.0 preferred, 1.0.0 too; only the folder, its `base/` and their `updates/<version>/` are searched, as the title does, so a renamed `updates.old/` is not built) tells the player first what it found (the dump's version, what the PS5 holds, a first install or an upgrade and how much is sent) and stages the game where the title looks (the title folder, or `updates/<version>/` for a console dump's update), generates and compiles the lifted C (`ps5-high144`) with `zig cc`, links and fake-signs `eboot.bin` without the PS5 SDK or bash, translates the SM86 shaders into `spirv/` (reusing desktop caches when present), stages `PPSA99193/`, the RomFS as one `romfs.nup` by default (`--romfs nup|copy|skip`), and streams deltas to the PS5 placeholder receiver (`--send <PS5_IP>`), writes the title to a USB drive (`--usb DRIVE`: `homebrew/PPSA99193`, exFAT for `romfs.nup`), or with the copy already on the console sends no game files and names its folder in `pitstop-game-dirs.txt` (`--console-game /data/...`) |
| `nup_reader.py` | Hash-checks resumed files across game versions; The PS5 builder's clean-room `.nup` reader (NUP v1 spec, MIT, a55uka): build id check and unpack of `exefs/` and `romfs/`; the desktop setup uses upstream's `tools/prepare/nup.py` |
| `nup_writer.py` | Writes the staged RomFS as one `romfs.nup` and the shaders as one `spirv.nup` (NUP v1, files stored raw, 16-byte aligned, each with its SHA-256) that the title reads in place (`runtime/sdk/fs/nup.c`): one file to send or copy to a drive instead of ~206,000 and ~46,000 |
| `ps5_prepare_common.py` | `prepare_ps5.py`'s dump check (versions from `recomp/versions.py`), copies (removing another version's leftover files), tool runs and SM86 spec step: its own copy of what it used from `tools/prepare/prepare.py` before upstream split that file for several game versions |
| `console_probe.py` | The launcher's PS5 setup wizard asks it (`launcher_console.cpp`): `find` scans this PC's local /24 networks for Pit Stop's receiver (19913) or an FTP server (2121, 1337), `check HOST` says what that console holds (receiver or FTP, a first install or an upgrade, each game copy's version from its `exefs/main` build id); reads only, tab-separated lines |
| `send_ps5.py` | Cross-platform `PIT1` TCP client (port 19913) that queries console state, checks batches against the console's `.pitstop-manifest.tsv` so updates only send changed files, and streams verified uploads; a large file goes on where a broken send left it (`"resume"`), the loose `romfs/` is removed once `romfs.nup` replaced it (`PIT1X`), the build's step shows on the placeholder (`PIT1T`), and files of 256 MiB and up go by the console's FTP server when one answers, checked and put in place by the receiver (`PIT1A`); with no receiver running, the whole title goes over the console's FTP server (`send_directory_ftp`: files to a temporary name, size checked, renamed into place; unchanged ones skipped by its record or the receiver's manifest; only named files ever deleted) |
| `titlectl.c` | Resident payload for the ELF loader (port 9021) that starts, stops and reports an installed title over one-line commands on port 9031 (`ping`, `status`, `launch`, `kill` <title>): Sony's launch calls tried in turn with a check that the process appeared, SIGKILL by title id to stop (ideas from phantomptr/ps5upload, GPL-3, no code) |
| `ps5run.py` | From the PC: uploads a file over FTP (`put`, `--replace` swaps one named file), runs commands in the console's shsrv telnet shell (`sh`, port 2323, needs elfldr; shsrv is GPL, not ours) and runs clang with its arguments in a response file (`cc`: shsrv crashed with 16+ arguments), each timed from send to prompt. `uv run tools/ps5/ps5run.py HOST put\|sh\|cc ...` |
| `trophy_companion.c`, `trophy_companion.py` | The trophy companion: a resident payload (sent to the ELF loader, port 9021) that posts the game's trophy toasts with libSceNotification, which a title process does not get (T-045, 08/12/2026). Listens on 127.0.0.1:9032 only for one-line commands (`ping`, `toast <json>` answered with `sceNotificationSend`'s code, `exit`); `runtime/trophies/ps5_trophy_notify.c` builds the JSON. `uv run tools/ps5/trophy_companion.py build \| send HOST`; built for the host with `-DCOMPANION_HOST_TEST` by `tests/runtime/test_trophies.py` |
| `bench.py` | Unattended benchmark: builds and sends `titlectl`, appends `BENCH = 1` (and `--set` keys) to the console's `mkw.ini`, kills any running copy, launches, follows `mkw.log` over FTP until `bench: result`, kills on a silent log or timeout, saves `build/run/ps5/<name>-<time>-mkw.log`, restores `mkw.ini`; `--runs N` side by side. `uv run tools/ps5/bench.py run HOST [--runs N]`; `bench.py ctl build \| send HOST \| HOST ping\|status\|launch\|kill` |
| `smoke.cpp` | Clears and presents a frame through the Vulkan Template's sample interface |
| `probe.c` | Logs the selected device's features, queue support and candidate guest memory ranges |
| `memory_probe.c` | Exercises the runtime platform's PS5 backing code on small CPU-only blocks and checks layout coexistence |
| `runtime_probe.c` | Exercises MKW's dispatcher and checks sealing of its host-owned table |
| `query_probe.c` | Optional native smoke check of the real SVC 0x06 output handler and checked guest-span copy-out |
| `pad_probe.c` | Optional live DualSense check using the template's existing pad readings and MKW's real input bindings |
| `alias_probe.c` | Checks direct backing and exact re-reservation of subranges inside the whole PS5 alias reservation |
| `ampr_stub.c` | Link stub naming the libSceAmpr exports the page-table probe imports (`build_smoke.py --page-table` links it as `libSceAmpr.prx`): a title's `sceKernelDlsym` finds nothing on the console |
| `page_table_probe.c` | Measures `sceKernelGetPageTableStats` across sparse image creation/binding, unbound tile readback, 1 GiB GPU-only allocation, 64 KiB vs 2 MiB direct mappings and 2 MiB aliases; reads the AMM VA ranges (`sceAmprAmmGetVirtualAddressRanges`) and the cost of a PRT aperture. Switches of `build_smoke.py --page-table`: `--unmapped-gpu-read` and `--prt-gpu-read` (GPU reads that may end the title), `--amm-pagetable-mib`, `--amm-multimap-gib` (param.json `amm` keys; absent by default) |
| `ps5_llvm-empty-base-align.patch` | LLVM patch for `build_clang_ps5.py`: the PlayStation ABI ignores the alignment of an empty base class, so `TrailingObjects` and `SmallVector<T, 0>` objects came out under-aligned; a realigned trailing array then ran past its allocation (corrupted `MachineInstr::ExtraInfo`, crash in tail merging at `-O1`). A zero-length member makes those bases non-empty without growing them |
| `ps5_llvm-lld-memory-files.patch` | LLVM patch for `build_clang_ps5.py`: named in-memory inputs and outputs for lld (`lld/Common/Driver.h`), so the console build ([ps5build/](../../ps5build/README.md)) links without its ~1 GB of objects and link outputs crossing a title's slow disk writes; an output's buffer is `malloc`'d (direct memory in a title), not LLVM's in-memory buffer, an anonymous `mmap` in the title's small flexible memory (issue #69) |
| `ps5_llvm-clang-big-stack-thread.patch` | LLVM patch for `build_clang_ps5.py`: clang runs its driver on a 64 MiB-stack thread on the PS5, whose payload main-thread stack `getrlimit` does not describe |
| `ps5_mesa-cache-db-io-unlocked.patch` | RADV patch: the shader cache's database (`src/util/mesa_cache_db*.c`, opened exclusive on the PS5) no longer holds a part's lock through its file writes. Writers take a second lock (`io_mtx`) for the streams and hold the index lock only to check and publish; lookups take the index lock alone and read hits with `pread`, so a miss (each compile looks its shaders up in every part) never waits for a write. A title's writes slow to ~2 MiB/s, and compiles had waited seconds on that lock, and draws on the compiles (T-008: 0.9-10.9 s frames and a 40.7 s hang on a cold cache, a 3.0 s frame warm). Access times go out with the next entry write; lookups skip a part known absent without a `stat` until the process makes one |
| `cache_db_test.py` | Host test of that patch: builds `cache_db_test.c` against the pinned `PS5_Mesa` cache database with and without it, with `fwrite` slowed to the console's rate; the unpatched build must show the stall (a lookup over 500 ms), the patched one keep lookups under 50 ms with every entry read back right (after a reopen, the batched access times, a compaction). `uv run tools/ps5/cache_db_test.py [--mesa DIR]` |
| `cache_db_test.c` | The test program `cache_db_test.py` builds: one writer thread with slowed writes, timed lookups (a miss over every part, a hit in the part being written) on the main thread |
| `ps5_mesa-linear-alloc-null.patch` | RADV patch: `linear_alloc_child` (`src/util/ralloc.c`) and the threaded layer return NULL for a missing context instead of asserting |
| `ps5_mesa-prt-sparse-arena.patch` | RADV patch: A dedicated 128 GiB PRT aperture above the 256 GiB direct-memory region (`radv_ps5_platform.c`), so unbound sparse tiles read zero without backing a shared zero block |
| `ps5_mesa-available-no-walk.patch` | RADV patch: the pool's available memory (`radv_ps5_platform.c`) is the kernel's largest free range again, one system call. The pinned revision walks every allocation of the pool for it (thousands of calls) once a second, on whichever thread asks VMA for the budget, the replay included |
| `ps5_mesa-sync-wait-monotonic.patch` | RADV patch: The queue's sync condition variable runs on `CLOCK_MONOTONIC` (Mesa's `u_cnd_monotonic`), the clock of `os_time_get_nano()` and of `radv_ps5_sync_wait_many`'s deadlines: as a C11 `cnd_t` (`CLOCK_REALTIME`) its 1 ms poll returned at once and spun; a first fix giving it a realtime deadline (`timespec_get`) made the poll last up to ~1 s on the PS5 and the game stalled in steps of ~960 ms (run regioncopy, 16/11/2026) |
| `ps5_mesa-videoout-acquire-monotonic.patch` | RADV patch: VideoOut's condition variable (`wsi_common_videoout.c`) runs on `CLOCK_MONOTONIC` too: the acquire's 20 ms wait for a free buffer got a monotonic deadline on a `CLOCK_REALTIME` C11 `cnd_t`, returned at once and spun on the lock the flip thread needs; frames waited out the 1 s acquire timeout and were skipped (stalls in ~960 ms steps, runs memgrow2 to mono, 16/11/2026) |

The `low48 coexist` and `high144 coexist` trials try 14 GiB stack and heap blocks at 48–62 GiB and 144–158 GiB.
Each trial holds the entire proposed layout, including the 64–128 GiB alias and the fixed windows, using separate
reservations for the sampled 64 KiB units and the complementary spans. The log reports full exact reservation
separately from backing at the stack's first and last units and at the module, kernel, and alias bases. Only those
five units are candidates for physical backing. The host-function window is only reserved. Both layouts are probe
inputs. `high144 coexist` held every span and backed all five samples on the console. The opt-in `ps5-high144`
profile uses those addresses. If neither full layout reaches its backing checks, the probe tests the module and
kernel samples in isolation after releasing the spans.

The `high144 lifecycle` probe uses the 144 GiB stack and 64 GiB alias bases. It checks zeroed memory on commit,
CPU read and write, queried protection of a 16 KiB page and
its writable neighbor, rejection of a 4 KiB protection request, and zeroing after decommit and recommit while the
alias block retains its contents. The log distinguishes raw native protection and query results from the wrapper's
intentional 4 KiB rejection. It logs `PS5 memory high144 lifecycle backing: passed` after successful cleanup.
The probe uses ordinary reads and writes on the owned blocks, with no deliberately faulting accesses.
Before the native-page lifecycle check, `raw-4KiB` calls the SDK directly on a 4 KiB slice between two 4 KiB
neighbors in one native page. It logs the raw protect result and the queried ranges and flags for all three slices.
The probe then restores and verifies read-write access across the owned 64 KiB block. The separate wrapper rejection
still tests the runtime's current policy, independently of what the SDK reports.
Each commit logs allocation and mapping separately, with the requested length, alignment, and raw SDK result.
For each block independently, `map-any` tries the same allocation at an OS-selected address with flags zero and
releases that mapping before `map-direct` tries the owned reservation. The log shows the physical offset and both
mapping results. A map-any failure still allows the fixed test. If temporary unmapping fails, cleanup runs before
the backing is released.
The backing path requests 64 KiB alignment for allocation and mapping, with protection checked in 16 KiB pages.
[Hookshot's PS5 guest mapping alignment](https://github.com/mihawk-99/PS5_Hookshot/blob/a3551c60e425f72461ab771ba39d987ec968ef8d/host/ps5/win32_ps5.c#L143-L149)

After those checks, the native title exercises the [mixed-page prototype](../../runtime/platform/ps5_mixed.c)
on one owned 64 KiB block at 144 GiB. It verifies guest RW, RO, NONE, and reserved slices in one native RW page,
zeroing after a partial recommit, and preservation of a sibling's data. It queries the native group after all four
slices become RO, then NONE, then RW again. Denied accesses are tested through checked pointers without
dereferencing them. The title requires `PS5 memory mixed-page: passed` before it presents a frame.

The runtime dispatch probe compiles [MKW's dispatcher](../../runtime/cpu/dispatch.c) into the same title. It uses
synthetic module and host callback addresses from `ps5-high144` and tests lookup, execution and register changes.
The native probe queries read-only protection over the dispatcher's 64 KiB host table and logs
`PS5 runtime dispatch: passed` on success. The host reference exercises the same callbacks and seals the table
with Linux `mprotect`. The dispatch table uses native page alignment and does not access guest memory.

The optional QueryMemory probe runs after the existing probes have released their mappings. It reserves two adjacent
64 KiB backing units at 144 GiB, then uses the real `mem_query` and SVC 0x06 output handler to copy a 40-byte result
across the unit boundary. It checks the result registers, null and overflowing pointers, and cross-page writes into
guest RO and NONE pages. Denied writes leave the entire destination unchanged. The title requires
`PS5 QueryMemory: passed` before presentation and releases the test span on either outcome.

The optional `--alias-subrange` build holds the exact `ps5-high144` windows with one 64 GiB alias reservation.
It backs two adjacent 64 KiB slots at 65 GiB and checks that their reserved neighbors remain inaccessible.
It unmaps and re-reserves the first slot while the second stays mapped, then verifies zeroing on recommit
and preservation of the second slot's data. The log records SDK statuses, returned addresses, and protection
ranges. If exact re-reservation fails, cleanup excludes the lost slot and the probe fails before any remap.
The native title requires `PS5 alias subrange: passed` before presentation.

## Build on Linux or WSL

### Native game target

Use the pinned SDK, Vulkan and Mesa checkouts below. The compiler needs the Vulkan, SDL3, Opus, libvpx, zstd and
xxHash headers plus the VMA header described in [the desktop build notes](../build/README.md). Pass portable
dependency header directories using `--include`. The SDK provides the target's system headers.

```sh
uv run tools/ps5/build_game.py --stack "$stack" --include "$headers" --inventory
uv run python recomp/gen.py --exefs "$MKW_GAME/exefs" --guest-layout ps5-high144 \
    --out build/ps5-game/generated --patches recomp/patches-mkw.txt
uv run tools/ps5/build_game.py --stack "$stack" --include "$headers" \
    --generated build/ps5-game/generated --exefs "$MKW_GAME/exefs"
```

`--inventory` compiles runtime units without game inputs and writes full and loader-reachable symbol inventories
in `build/ps5-game/inventory-objects/`. The private build compiles the local lift into the title with its built-in
module tables and writes the corresponding reports under `game-objects/`. Any extra native dependency archives
are passed with `--library`. The loader stage currently depends on unresolved runtime platform and library APIs.
If the link succeeds, the packager writes `build/ps5-game/title/dist/PPSA99193/` and stages the verified ExeFS
inputs there. The title's checkpoint is the `PS5 loader: verified, relocated and sealed` log before guest constructors.

### Smoke toolchain and package

Use Clang 18 or newer and the host dependencies required by [PS5_Vulkan's build](https://github.com/mihawk-99/PS5_Vulkan/tree/7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc).
The host `mesa_clc` build worked with LLVM and Clang 22.1.8, LLVM/SPIR-V Translator 22.1.8, SPIRV-Tools 2026.4.1,
and glslang 16.6.0. [Khronos translator release](https://github.com/KhronosGroup/SPIRV-LLVM-Translator/releases/tag/v22.1.8)

Use matching LLVM, Clang development headers and libraries, and `LLVMSPIRVLib` major and minor versions. Put that
LLVM's tools and `glslangValidator` on `PATH`. For a local install, add the translator and SPIRV-Tools pkg-config
directories to `PKG_CONFIG_PATH`. Set `LLVM_CONFIG` to the chosen `llvm-config` and `PS5_CLANG` to the matching
`clang` when multiple LLVM versions are installed.

Place these sibling checkouts in a local directory, using the names in the table. The revisions come from
[Hookshot's PS5 beta](https://github.com/mihawk-99/PS5_Hookshot/blob/ps5-v0.1.0-beta.1/ps5/build-title.sh) and the
template's own dependencies.

| Checkout | Revision |
| --- | --- |
| [PS5_VulkanTemplate](https://github.com/mihawk-99/PS5_VulkanTemplate) | `91179df760df1e6c6f2d4d172bc435319d79ff3c` |
| [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) | `7f492b4c6f67a4e8c8c67a4272cfeef22abea9cc` |
| [PS5_Mesa](https://github.com/mihawk-99/PS5_Mesa) | `25771336e69cad54f8d8a6dacdfa198fd00cf9a9` |
| [PS5_PayloadSDK](https://github.com/mihawk-99/PS5_PayloadSDK) | `611893fc25ef3e138f5bc2c90d829d8b58174cd2` checked out, with `b83202be73e930050e00de0f1b4d9ec46c0391bf` also available in its history |

From the MKW repository, with `stack` set to the absolute path of that directory, prepare the local dependencies and
build the smoke title.

```sh
git -C "$stack/PS5_VulkanTemplate" submodule update --init external/glm
git -C "$stack/PS5_PayloadSDK" fetch origin b83202be73e930050e00de0f1b4d9ec46c0391bf
(
    set -e
    cd "$stack/PS5_Vulkan"
    bash tools/setup-native-dependencies.sh
    make || { test -x build/host/ps5-native-tool && test -s runtime/libc.prx; }
    PS5_MESA_REVISION=25771336e69cad54f8d8a6dacdfa198fd00cf9a9 bash tools/build-radv.sh release
)
uv run python tools/ps5/build_smoke.py --stack "$stack"
```

`make` also builds PS5_Vulkan's demo. The smoke title uses the generated `ps5-native-tool` and `libc.prx` from that
step and can proceed once both exist.

The output is `build/ps5-smoke/title/dist/PPSA99192/`. The build stages the template's license notices with the title.
Add `--alias-subrange` to build the ownership experiment under `build/ps5-smoke-alias/title/dist/PPSA99192/`.
`--prepare-only` requires just the pinned template and GLM submodule and generates the sample sources without a console
toolchain. Generated files and the template's isolated Git project stay under `build/ps5-smoke/`.

Add `--query-memory` to build the optional native probe. It writes to
`build/ps5-smoke-query/title/dist/PPSA99192/` with the same title ID. The probe's C objects use Clang 22 against the
pinned title SDK. Set `LLVM_CONFIG` to the desired LLVM 22 `llvm-config` executable if `llvm-config-22` is outside
`PATH`. The probe uses the runtime's memory query code with an empty guest module and thread state.

Add `--dualsense` to build the optional input probe in `build/ps5-smoke-dualsense/title/dist/PPSA99192/`.
It uses the same Clang 22 toolchain. Once the frame appears, release Cross, then press and release it within
900 frames (about 15 seconds at 60 Hz). The frame turns green while Cross maps to MKW's A button and returns to blue
on release. The kernel log records the mapped A transitions, stick values, and `PS5 DualSense input: passed` or
`failed` at the end. An intercepted or disconnected reading clears held input and cannot count as a release.

## Upload to the console

Start the PS5's FTP server with anonymous access. Use the console's IP address and set `PS5_FTP_PORT` if the server
uses a port other than `2121`. The `app` argument is optional.

```sh
python3 tools/ps5/deploy.py 192.168.1.50 app --dry-run
python3 tools/ps5/deploy.py 192.168.1.50 app
```

Select one optional package using the same flag as the build command. All packages publish to the same console title
ID and retain the previous title in the backup folder.

```sh
python3 tools/ps5/deploy.py 192.168.1.50 app --query-memory --dry-run
python3 tools/ps5/deploy.py 192.168.1.50 app --dualsense --dry-run
python3 tools/ps5/deploy.py 192.168.1.50 app --alias-subrange --dry-run
```

Remove `--dry-run` to upload the selected package.

The dry run validates the local package and prints the plan without connecting. An upload stages the files under
`/data/homebrew/.mkw-smoke-PPSA99192-stage-<unique>` and reads each one back for SHA-256 verification before publishing
`/data/homebrew/PPSA99192`. An update retains the previous folder under the printed
`.mkw-smoke-PPSA99192-backup-<unique>` name. If the final rename is rejected, the uploader restores the prior folder
when the destination is free.

If a connection loss leaves publication unconfirmed, inspect the printed title, stage and backup paths over FTP.
If the title folder is absent and a backup exists, restore the backup to `PPSA99192`. Remove the empty
`.mkw-smoke-PPSA99192-publish` lock only after confirming no upload is publishing and the title folder is in the
intended state.

## Console result

Launch the title in an existing PS5 homebrew environment. Look for a blue frame followed by the title exiting, and save
the `MKW PS5 Smoke` kernel log. Record which PS5 model ran the test. The Vulkan report includes both the requested
instance API and the selected GPU's API and driver versions. The reservation report prints requested ranges, returned
addresses and error codes, then summarizes the first requested address and size that did not match. `relocated`
means the hint was not honored. The probe releases those reservations immediately and releases the exact reservations
after each trial. Compare `low36 whole` with `low36 segmented` for request-size effects. An exact result is scoped
to this title's process and load order. The subsequent `PS5 memory` lines report backing and protection separately.
