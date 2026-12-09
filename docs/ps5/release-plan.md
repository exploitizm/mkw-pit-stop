# PS5 release plan

How a Mario Kart World: Pit Stop release (`ps5-X.Y.Z`) is qualified and staged. An agent asked to draft or prepare a
release follows this page and drives it with [`tools/ps5/release_verify.py`](../../tools/ps5/release_verify.py); the
packing itself is [`tools/ps5/release_ps5.py`](../../tools/ps5/release_ps5.py). The script stops at the two places
where a person decides: before the console is touched, and before anything is published.

```bash
uv run tools/ps5/release_verify.py --version X.Y.Z --dry-run
uv run tools/ps5/release_verify.py --version X.Y.Z --host PS5_IP --yes-console
```

## Scope by version number

| Release | Example | Game versions benched |
|---|---|---|
| Major (`X.0.0`) or minor (`0.X.0`): patch number 0 | `0.5.0` | every supported version: `1.0.0`, `1.8.0`, `1.9.0` (`recomp/versions.py`) |
| Patch (`X.Y.Z`, Z > 0) | `0.5.1` | the newest supported version only (`1.9.0`) |

Every release, patch included, goes through backup, clean deploy, the gate, restore, staging and the final approval.
`--versions 1.8.0,1.9.0` overrides the matrix (say why in the summary).

## Phase 0: preflight (offline, `--stage preflight`)

1. `fork/main` holds every planned pull request and its CI is green; the release is made from a fresh worktree off it
   (`build/wt-rel-<version>`), with `CHANGELOG.md`'s `ps5-<version>` section written.
2. The script checks: a clean git tree, `tools/git/cfg_rows.py`, `tools/docs/check.py`, `ruff check tools sm86`,
   `ruff format --check` on its own files, `pytest tests/ps5` (`--pytest all` for every test),
   `docs/ps5/release-baselines.json`'s schema.
3. Runtime PGO + ThinLTO: `build/pgo/rt.profdata` is present and `build/ps5-game/inventory-objects/runtime-build.json`
   says `pgo: use, lto: thin` (`build_game.py --inventory`). Retake the profile when the runtime's hot paths changed
   since the last release ([ps5.md](ps5.md)).
4. Each game version's dump: `--dump-100/--dump-180/--dump-190`, else `MKW_DUMP_100/180/190`, else `build/game100`,
   `build/game180`, `build/game190`. Each must be the version it is given for (the builder's own check,
   `ps5_prepare_common.check`): a folder holding a base and its update builds the update, so point at the folder of
   the version wanted. Dump paths never go into git.
5. **Ask the user before the console is touched.** Without `--yes-console` the script refuses every console stage.

## Phase 1: backup (`--stage backup`)

`profile/`, `backups/`, `mods/` and `mkw.ini` of `/data/homebrew/PPSA99193/` are copied to
`build/release-backups/<version>-<time>/files/`, each file's size compared with the console's listing and its SHA-256
written to `backup.sha256.json`. Nothing on the console is removed until that manifest checks out against the files.

## Phase 2: the benchmark matrix (`--stage bench`)

For each game version, oldest first:

1. **Clean.** The title is killed, then the files of `/data/homebrew/PPSA99193/` are listed and removed one by one.
   Never touched: anything outside that exact folder (the script refuses any other path, its parent included),
   `updates/` and `game/` (a game copy kept on the console), `pitstop-game-dirs.txt` and `sce_sys/` (the registered
   title). No recursive delete: on 22/11/2026 one removed the console's game dump. Files the game owns (`profile/`,
   `logs/`, `cap/` ...) may refuse FTP; they are reported. A cache or build file that stays stops the run.
2. **Build fresh.** `prepare_ps5.py --source <dump> --work build/release-work/<version>/<game version> --bundle
   build/ps5-game`: `gen.py`, `eboot.bin` and `mkw.sym` linked with the PGO + ThinLTO runtime, `spirv.nup`, the
   RomFS as `romfs.nup`. The same builder players run.
3. **Deploy** over FTP (a full send onto the clean folder) with the benchmark `mkw.ini`: `FPS = 60`,
   `FRAMEGEN = off`, `RESOLUTION = 1080`.
4. **Cold boot:** a 1-rally Knockout Tour (`MKW_BENCH=ko`) from the first launch: it must reach its result, and it
   warms the shader and pipeline caches.
5. **The measured run:** a 2-rally Knockout Tour, warm (`tools/ps5/bench.py`'s `run_once`, `BENCH_RALLIES=2`).
   Logs and `result.json` go to `build/release-bench/<version>/<game version>/`.

Measured from the log: `avg_fps`, `low_1pct_fps`, `low_01pct_fps`, `worst_frame_ms` (`bench: result`),
`frames_over_33ms`, `frames_over_50ms` (`bench: frames over`), `free_min_mib`, `largest_min_mib`, `oom_reliefs`
(`bench: memresult`), `game_speed_min` (`game: speed` windows logged while racing, between `race: in a race` and `race: out of the race`: the dynamic frame rate keeps races at 1.00x but not a rally's opening), `frames_over_500ms` (`perf: slow
frame` lines and the worst frame), `fatals` (`FATAL` lines), `crashes` (no result line, or the run ended another way).

A run stopped halfway resumes: a version with a result is not benched again without `--rebench`.

## Phase 3: the gate

- **Always, with or without a baseline:** 0 crashes, 0 fatals, 0 out-of-memory reliefs, 0 frames over 0.5 s, the
  race at 0.98x speed or more, a cold boot that reached its result. A metric missing from the log fails.
- **Against the last release** ([`release-baselines.json`](release-baselines.json)): `avg_fps`, `low_1pct_fps`,
  `low_01pct_fps`, `free_min_mib` and `largest_min_mib` each at least 98 % of the baseline's. Higher always passes.
- **No baseline** for a version (`null`): `NEW_BASELINE`, a pass; its numbers become the baseline on approval.
- **A failure stops the release**: the console is still put back (Phase 4), nothing is packed, and the table and logs
  go to the user.

## Phase 4: restore (`--stage restore`)

The daily driver (`--daily-driver`, default `1.9.0`) is left deployed: nothing to do when it was the last version
benched, else it is cleaned, built and deployed again. Then the backup's files are uploaded and each is read back and
compared with its SHA-256. The user's own `mkw.ini` comes back with them; a console that had none gets an empty one.
Visual check on the TV and a quick pass over the Pit Stop features (input, haptics, triggers, gyro, light bar,
compact HUD, GameBanana, save backups, trophies, Home and resume) are the user's, on the daily driver.

## Phase 5: staging (`--stage package`)

`release_ps5.py --version X.Y.Z --target all --with-toolchain --include-radv` packs the placeholder zip and the
builders (it refuses game content and a runtime without PGO + ThinLTO). The script then checks every file of
`SHA256SUMS`, the placeholder's `sce_sys/param.json` `contentVersion` (`0.5.0` is `01.005.000`, what ProsperoStore
compares), runs `release_ps5.py --check-dir` on the unzipped placeholder, and writes
`build/release/ps5/RELEASE_SUMMARY_<version>.md`: the scorecard with deltas, the artifacts with sizes and SHA-256, the
notes file `release_ps5.py` made, and the ProsperoStore entry.

## Phase 6: final approval

`release_verify.py` has no tag, push, release or upload command. Show the user the summary and wait for an explicit
yes. Then, by hand: tag `ps5-X.Y.Z`, push the tag, `gh release create` with the staged assets and notes, the
ProsperoStore catalog update, and the new baselines:

```bash
uv run tools/ps5/release_verify.py --version X.Y.Z --update-baselines
```

which writes every benched version's numbers into `release-baselines.json` (refused when any failed its gate), to be
committed with the release's notes.
