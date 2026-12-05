// The texture descriptor slot table (vk_tex_slots.c): slot ids are 20 bits; the slots live in fixed-size pages of
// SLOT_PAGE slots, each allocated the first time an id in it is registered, found through a fixed array of page
// pointers. Why not one array grown by doubling: TexSlot is 184 bytes on the PS5 build, so 262,144 slots were one
// contiguous 48 MiB realloc and 524,288 one of 96 MiB, and the PS5's C heap (direct memory) had only 32-64 MiB in one
// piece with 300-520 MiB free in all at race load: "out of memory for texture slots" (grace-g1/g3, 05/12/2026). A page
// is 1,024 slots (184 KiB); the page table 8 KiB. A page never moves or goes before shutdown, so a TexSlot pointer
// stays valid across a registration (the realloc moved every slot), also while tex_lock is let go.
//
// The lookup costs what the array's did: a bounds check, one load of the page pointer (the 8 KiB table stays in cache)
// and the index. Built alone by tests/runtime/test_tex_slot_pages.py.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define SLOT_ID_BITS 20
#define SLOT_PAGE_BITS 10
#define SLOT_PAGE (1u << SLOT_PAGE_BITS)
#define SLOT_NPAGES (1u << (SLOT_ID_BITS - SLOT_PAGE_BITS))

typedef struct {
    uint8_t *pg[SLOT_NPAGES];   // NULL: no id of that page registered yet. Written under the owner's lock (release)
    uint32_t npages;            // pages allocated
    int top;                    // highest id registered through slot_page_make (0 at first)
} SlotPages;

// The slot of id, or NULL when id is out of range or its page was never made. esz: the slot's size (a constant at the
// call site, so the index is a shift or a small multiply).
static inline void *slot_page_at(const SlotPages *t, int id, size_t esz) {
    if ((uint32_t)id >= (1u << SLOT_ID_BITS)) return NULL;
    uint8_t *p = __atomic_load_n(&t->pg[(uint32_t)id >> SLOT_PAGE_BITS], __ATOMIC_ACQUIRE);
    return p ? p + ((uint32_t)id & (SLOT_PAGE - 1)) * esz : NULL;
}

// The slot of id, its page made (zeroed) if it has none. NULL when id is out of range or the page's SLOT_PAGE * esz
// bytes could not be allocated; *made is set to 1 when this call made the page. Caller holds the table's lock.
static inline void *slot_page_make(SlotPages *t, int id, size_t esz, int *made) {
    if (made) *made = 0;
    if ((uint32_t)id >= (1u << SLOT_ID_BITS)) return NULL;
    uint32_t pi = (uint32_t)id >> SLOT_PAGE_BITS;
    uint8_t *p = t->pg[pi];
    if (!p) {
        p = calloc(SLOT_PAGE, esz);
        if (!p) return NULL;
        __atomic_store_n(&t->pg[pi], p, __ATOMIC_RELEASE);
        t->npages++;
        if (made) *made = 1;
    }
    if (id > t->top) t->top = id;
    return p + ((uint32_t)id & (SLOT_PAGE - 1)) * esz;
}

// Frees every page (shutdown, caller holds the lock and no reader is left).
static inline void slot_pages_free(SlotPages *t) {
    for (uint32_t i = 0; i < SLOT_NPAGES; i++) free(t->pg[i]), t->pg[i] = NULL;
    t->npages = 0;
    t->top = 0;
}
