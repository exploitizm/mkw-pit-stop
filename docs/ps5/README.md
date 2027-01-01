# docs/ps5

Mario Kart World: Pit Stop, the PS5 port of this project, and what it brought that the PC build shares (multiplayer,
the Pit Stop overlay).

When asked to draft or prepare a PS5 release (major, minor or patch), follow [release-plan.md](release-plan.md) and
drive it with `tools/ps5/release_verify.py`.

| File | What it is |
|---|---|
| [installation.md](installation.md) | Installing Pit Stop on a PS5: the placeholder title, then building the game on the console (Build on this PS5) or on a PC |
| [updating.md](updating.md) | Updating: a new Pit Stop release, a newer version of the game dump, moving the dump |
| [ps5.md](ps5.md) | Mario Kart World: Pit Stop (PS5 port): architecture, memory, frame rate, profiling and release flow |
| [on-console-build.md](on-console-build.md) | Building on the PS5 itself, for players without a PC: clang and lld running on the console, what broke and how it was fixed (the PlayStation ABI's empty-base alignment), and the plan for a builder app other recomps can reuse |
| [pdirect.md](pdirect.md) | For developers: building the title with the second back end, `MKW_GPU=pdirect`, from public sources and your own dump: toolchain, libraries, ProsperoDirect, the shader pack, installing |
| [multiplayer.md](multiplayer.md) | Split screen, local wireless over the LAN and over the internet (lobby, invite codes, relay): what the game does, the protocol, security, limits, settings, tests, what a lobby costs |
| [release-plan.md](release-plan.md) | How a release is qualified and staged: scope by version number, console backup, clean-console Knockout Tour benches per game version, the 2 % gate, restore, packing, the final approval (`tools/ps5/release_verify.py`) |
| `release-baselines.json` | Each game version's benchmark numbers from the last approved release, the gate's reference (`null` until a version's first release run) |
| [roadmap.md](roadmap.md) | The PS5 port's roadmap: the console's measurements, what was tried and dropped, and the open items |
| [pit-stop.md](pit-stop.md) | Controller-first design for the in-game Pit Stop settings overlay |
| `release-template-ps5.md` | What every PS5 release's notes repeat (requirements, PC preparation, console transfer, updating, known issues, reporting); `tools/build/notes.py --template docs/ps5/release-template-ps5.md` fills it |
