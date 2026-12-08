// Guest heap census (heap_census.c): MKW_HEAP_CENSUS=1 reads the game's heap tree (1.8.0 and 1.9.0) every 120 s on its own thread
// and logs how much of the backed guest memory is free inside the game's ExpHeaps ("census: ...").
#pragma once
#include <stdint.h>

void heap_census_start(void);
// The texture heap's free blocks as [lo, hi) pairs, at most max; -1 when it is not known (vk_mem_upload.c pack_step)
int texheap_free_ranges(uint64_t (*out)[2], int max);   // complete walk of agl::TextureDataMgr free blocks, or -1 if unready/mutated
int texheap_bounds(uint64_t *base, uint64_t *size);     // managed storage [base, base+size) of agl::TextureDataMgr (1 valid, 0 not)
