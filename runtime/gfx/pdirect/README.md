# runtime/gfx/pdirect

`MKW_GPU=pdirect`: a second back end for the PS5 that records the GPU's packets itself, through the NVN2 adapter of
[ProsperoDirect](https://github.com/exploitizm/ProsperoDirect) (MIT, a library of its own), without Vulkan, RADV or VMA. Vulkan stays the default and the
fallback. **The library is not part of this repository**: a build without it leaves this folder's code out and refuses
`MKW_GPU=pdirect`. With it: `tools/ps5/build_game.py --pdirect DIR` (its checkout, for `include/pdirect/`) and
`--library .../libpdirect.a`.

| File | What it is |
|---|---|
| `pdirect_backend.c` | Between `GfxBackend` and the adapter: one thread records and submits in the game's order, one presents; memory pools, the write watch, time reports in the game's clock, presents at the game's interval |
| `pdirect_backend.h` | The back end and what it needs of the front end |
| `pdirect_prog_key.c`, `sha256.h` | The key under which a program's translation is found in the shader pack |

It reads its shaders from a pack beside the title (`game.pdpackz`, else `game.pdpack`), compiled from the prepared SPIR-V
by the library's tools. Translate that SPIR-V with `tools/shaders/translate.py --mesh-own-sizes` into a folder of its
own: the mesh programs then keep the vertices and triangles they declare, which smoke and skid marks need.

Measured on a PS5 on 01/01/2027, game 1.9.0, same fixed resolution, medians of three Grand Prix runs each, this back end against
Vulkan: recording 2.84 against 6.05 us of CPU time a draw with one player, 2.29 against 5.04 with four; GPU 5.00 against
5.24 ms and 13.3 against 15.5 ms; mean frame with four players 27.0 against 34.2 ms; least free memory 3150 against
2101 MiB and 2138 against 439 MiB. The worst frame was longer: 114 against 96 ms with one player, 141 against 97 with
four. Known differences in the picture: in three captured race frames the rim of a tail light and part of a tuft of
grass are shaded differently (cause not found); occlusion queries are not implemented.

| Variable | Effect |
|---|---|
| `MKW_PDIRECT_PACK=<file>` | Another shader pack |
| `MKW_PDIRECT_MISSING=<file>` | Where the programs go that the pack does not have |
| `MKW_PDIRECT_PACE=0/1/2` | Finished frames go out at once, at the time the game names, or (default) as far apart as it asks for and never after that time |
| `MKW_PDIRECT_RUN=<pages>` | Pages that a row of write faults opens at once, at most (4) |
| `MKW_PDIRECT_OPEN=<faults>` | After that many write faults in one 2 MiB block the next one opens the rest of it (8; 0: off) |
| `MKW_PDIRECT_IDLE=<submissions>` | Textures unused for longer are compared at their next use instead of watched (0: off) |
| `MKW_PDIRECT_HOT=<n>` | Pages written often are protected again more seldom (1: off) |
| `MKW_PDIRECT_KEEP=<submissions>` | While images take more and more memory, textures unused for that long go (300) |
| `MKW_PDIRECT_KEPT=<MiB>` | Freed mappings kept for the next image of the same size (64) |
| `MKW_PDIRECT_CULL=1`, `MKW_PDIRECT_CORE=<n>` | Experiments without a gain so far: vertex shaders that drop hidden triangles; a processor for the worker alone |
| `MKW_PDIRECT_OFF=<sum>` | Leaves parts out, to find a fault: 1 BC1, 2 uploads by the GPU, 4 dropping sparse pages, 8 copies of uniform blocks... (listed in `pdirect_backend.c`) |
| `MKW_PDIRECT_LOG`, `_TRACE`, `_SLOW=<ms>`, `_SPANS=<n>`, `_MEMTRACE=<file>` | Logs: pools and the watch, each frame's time, slow submissions, GPU time by pass, memory mappings |
| `MKW_PDIRECT_DUMP`, `_PASSES`, `_SAVE`, `_WALK=<key>`, `_BURST=<frame:count>` | Pictures and figures of single frames, for finding faults, written to `/data/pagc/live`, which must exist; most stop the game for seconds |
