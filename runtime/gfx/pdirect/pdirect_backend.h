// The back end of MKW_GPU=pdirect (pdirect_backend.c) and what it needs from the front end and from ProsperoDirect beyond pdirect/nvn2.h.
#pragma once
#include <stdint.h>
#include "gfx.h"
#include "pdirect/pdirect.h"
extern const GfxBackend gfx_pdirect_backend;
uint64_t pd_replayed_submits(void);        // gfx_replayed_submits with this back end
uint32_t pdirect_fence_seen(const PdirectDevice *d); // the newest fence value the GPU has written
void pdirect_parallel(void (*work)(void *arg, uint32_t i), void *arg, uint32_t count);
