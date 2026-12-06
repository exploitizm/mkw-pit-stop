# runtime/gfx/vk/tex

Textures: a cache of NVN images as Vulkan images, uploads with deswizzle and ASTC, descriptor slots and samplers,
sparse and precomputed BC7.

| File | What it is |
|---|---|
| `vk_texture.c`, `vk_tex_internal.h`, `vk_formats.c` | Image cache: its state, keys and statistics; the header is what the `vk_tex_*.c` parts share; NVN to Vulkan format table |
| `vk_tex_image.c` | Image creation; which ASTC images go to BC7, BC1 or stay RGBA8 (arrays and cube maps with slices of 64x64 or more count their layers; `MKW_ASTC_BC_ARRAYS=0` keeps the per-slice rule) |
| `vk_tex_gfx9.c`, `vk_tex_gfx9.h` | The GFX9 RADV decision on block-view COLOR_ATTACHMENT, free of Vulkan so `tests/runtime/test_gfx9_block_ca.py` builds it alone |
| `vk_tex_evict.c` | Image destruction, freed entries (kept up to a cap; past it, those a later image was written over go: `MKW_TEX_OVERWRITTEN`), eviction under memory pressure (never of an entry pinned by an upload in progress, `tex_pin`) and the list of textures the GPU wrote |
| `vk_tex_upload.c` | Uploads with deswizzle and ASTC, the check of whether the storage changed, ASTC copies between images of different formats (decoded from the source's storage), copies out of CPU-written textures read region by region from their storage (`vk_texture_region_copy`, `MKW_TEX_REGION_COPY`), and `MKW_ASTC_BC_CHECK` (BC re-encoded uploads against their RGBA8 decode) |
| `vk_tex_pressure.c` | Eviction under VRAM pressure (`MKW_TEX_PRESSURE`, off unless set: no gain measured on a GTX 1050 Ti): past 90 % of the live budget in VMA's blocks, the recreatable textures idle the longest go until the allocations are at 80 %; with the driver's usage over the budget, every idle texture that spilled into a host heap at the `MKW_GPU_MEM_LIMIT` cap goes too, as NVIDIA's driver keeps those in VRAM all the same (on Windows an allocation rarely fails: past the budget the driver moves memory out of the GPU and the game slows down) |
| `vk_tex_pressure.c` | Eviction under VRAM pressure (`MKW_TEX_PRESSURE`, off unless set: no gain measured on a GTX 1050 Ti): past 90 % of the live budget in VMA's blocks, the recreatable textures idle the longest go until the allocations are at 80 %; with the driver's usage over the budget, every idle texture that spilled into a host heap at the `MKW_GPU_MEM_LIMIT` cap goes too, as NVIDIA's driver keeps those in VRAM all the same (on Windows an allocation rarely fails: past the budget the driver moves memory out of the GPU and the game slows down); `MKW_TEX_RACE_PURGE` (off unless set): out of a race, every recreatable texture once, then the idle ones every 20 s, so the texture pool's blocks can empty and go back |
| `vk_tex_evict.c` | Image destruction, freed entries (kept up to a cap; past it, those a later image was written over go: `MKW_TEX_OVERWRITTEN`), eviction under memory pressure and the list of textures the GPU wrote |
| `vk_tex_upload.c` | Uploads with deswizzle and ASTC, and the check of whether the storage changed |
| `vk_tex_alias.c` | Storage aliases (`MKW_TEX_ALIAS`) and GPU writes to mirrored textures |
| `vk_tex_move.c` | Textures the game moves to other storage (its texture heap's compaction) keep their image: a released entry whose image is its last upload takes the new address when the new storage hashes the same (`MKW_TEX_MOVE`, off; `count` only counts); a candidate is held from the release sweep for 10 frames under a 64 MiB cap, as the second hop of a move comes 4 or more frames after the first |
| `vk_tex_slots.c` | Texture and sampler descriptor slots, and the VkSamplers |
| `vk_tex_slot_pages.h` | The texture slot table in fixed 1,024-slot pages by id: no contiguous block larger than a page (the doubled array asked the PS5 heap for 48/96 MiB in one piece), slots never move |
| `vk_tex_texel.c` | ReadTexels / WriteTexels |
| `vk_tex_wb.c` | CPU reads of what the GPU wrote: mirrored textures written back to their storage (at an invalidate, memcpy or ReadTexels, and the small ones at their fence), from the copy recorded after a pitch texture's dispatch when there is one |
| `vk_astc.c` | ASTC on the GPU: decoded by compute and recompressed to BC7 or BC1 (`MKW_ASTC_BC7`), in chunks of 32 MiB of texels (a larger region in bands of block rows) through one kept scratch buffer |
| `vk_sparse.c` | MKW's own: sparse textures as Vulkan sparse images, tiles bound at each `MapVirtual`; cube compatibility only for cube targets; private small-mip backing initialized separately from shared tiles and sparse resources released before allocator shutdown; with `MKW_SPARSE_STALE=1` a layer whose memory a later whole-layer `MapVirtual` mapped again is unbound (the terrain arrays' ring of 5 layers); counts binds, unbinds and, on the PS5, the page-table units the binds take and give back |
| `vk_sparse_stale.h` | `MKW_SPARSE_STALE`'s rule: a block bound by an earlier whole-layer request to a slot a later one binds in the same image is stale; single-page requests and blocks of one request never are |
| `vk_texpre.c` | MKW's own: BC7 of the ASTC textures encoded offline (`MKW_TEXPRE`, off) |
