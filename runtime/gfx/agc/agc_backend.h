// The back end of MKW_GPU=agc (agc_backend.c) and what it needs from the front end and from ps5_agc beyond pagc/nvn2.h.
#pragma once
#include <stdint.h>
#include "gfx.h"
#include "pagc/pagc.h"
extern const GfxBackend gfx_agc_backend;
uint64_t agc_replayed_submits(void);        // gfx_replayed_submits with this back end
uint32_t pagc_fence_seen(const PagcDevice *d);   // the newest fence value the GPU has written
void pagc_parallel(void (*work)(void *arg, uint32_t i), void *arg, uint32_t count);
