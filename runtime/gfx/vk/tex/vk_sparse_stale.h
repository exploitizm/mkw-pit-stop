// MKW_SPARSE_STALE: which binding of a sparse tile slot is an old alias the game left behind (vk_sparse.c).
//
// Why: the terrain arrays (8192x8192x68 BC6H and two ASTC arrays) keep their texels in a ring of 5 physical layers. A
// layer the course needs next is mapped, whole, onto one ring entry with one MapVirtual request (1,344 pages for the
// BC6H array, 336 for the ASTC ones), and the layer that held that entry before is never unmapped (MapVirtual "0.0 MiB
// unmapped" in every log; build/cap/booth: layers 28-30 mapped onto the pages of layers 12-15, 06/12/2026). Each old
// layer stays bound to the same slots as the new one, and on the PS5 every 2 MiB of bound address space holds a CPU and
// a GPU page-table unit: in a Knockout Tour the bound blocks grew by 2 layers per array every 20-40 s with no new slot
// (38,048 -> 61,854 blocks in 2 min, slots 25,238 -> 25,594), +573 GPU / +574 CPU units a minute (M1 baseline report).
// The game samples a layer only while it holds the ring entry: the old one reads the new layer's texels on the console.
//
// Rule: a bulk request (a whole layer, at least SPARSE_STALE_BULK pages) that binds a block of image `img` to a slot
// another block of the same image was bound to by an earlier bulk request makes that block stale: the caller unbinds it
// if it still names the slot. Bindings made by small requests (single pages: the 6144x6144x2 image maps each page
// 4 times, one request each) neither go stale nor make another go stale, and two blocks bound in the same request
// (one generation) both stay. Generation 0 means "not a bulk request".
#pragma once
#include <stdint.h>

#define SPARSE_STALE_BULK 32u   // pages (64 KiB each): one 2 MiB stretch of address space, a page-table unit's worth

typedef struct {
    uint64_t img;    // image id of the block that bound the slot last (0: none)
    uint32_t blk;    // that block's index in the image
    uint32_t gen;    // the request generation that bound it (0: a small request or a bind outside any request)
} SparseOwner;

// Block `blk` of image `img` is being bound to the slot whose owner is *o, by request generation `gen`. Returns 1 with
// the block in *stale when the slot's last owner is an older bulk binding of another block of the same image, then
// makes this block the owner (the first block of a generation stays owner for the rest of it).
static inline int sparse_stale_claim(SparseOwner *o, uint64_t img, uint32_t blk, uint32_t gen, uint32_t *stale) {
    if (gen && o->img == img && o->gen == gen) return 0;   // same request: both stay
    int old = gen && o->gen && o->img == img && o->blk != blk;
    if (old) *stale = o->blk;
    *o = (SparseOwner){img, blk, gen};
    return old;
}
