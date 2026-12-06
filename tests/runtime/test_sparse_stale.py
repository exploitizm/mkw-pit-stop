"""Check MKW_SPARSE_STALE's rule (runtime/gfx/vk/tex/vk_sparse_stale.h), built alone under AddressSanitizer and UBSan.

Why: the terrain arrays keep their texels in a ring of 5 physical layers; each layer the course needs next is mapped,
whole, onto a ring entry and the layer that held it is never unmapped (build/cap/booth, 06/12/2026). Every old layer
stayed bound, and on the PS5 each 2 MiB of bound address space holds a page-table unit: +573 GPU / +574 CPU units a
minute in a Knockout Tour. The harness binds blocks the way vk_sparse.c's bind_page does (claim, then unbind the stale
block if it still names the slot) and checks:
- the ring: 68 virtual layers mapped in turn onto 5 physical ones keep 5 layers bound, so the 2 MiB windows bound stay
  at 5 layers' worth instead of growing with every layer (the drain); off, they grow as on the console run;
- an image's first binds (one generation) and a request mapping two layers onto the same pages keep both;
- single-page requests (the 6144x6144x2 image maps each page 4 times) never make a block stale;
- a layer mapped again takes its pages back and the layer that had them goes stale;
- a new image at a destroyed one's place (new id) never unbinds the new image's blocks for the old image's owner.

Run: uv run pytest tests/runtime/test_sparse_stale.py
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

TEX = Path(__file__).resolve().parents[2] / "runtime/gfx/vk/tex"

HARNESS = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_sparse_stale.h"

// A model of one sparse image: LAYERS virtual layers of BLK blocks (one block per 64 KiB page, as the BC6H array's
// tiled levels: 1,344 pages a layer), each block bound to a slot or to nothing; slots keyed by physical page.
enum { LAYERS = 68, BLK = 1344, RING = 5, WIN = 32 };   // WIN: blocks in 2 MiB
typedef struct { SparseOwner own; int refs; } Slot;
static Slot slots[RING * BLK + 4096];
static Slot *bound[LAYERS * BLK];
static uint32_t gen_ctr;
static int stale_on, n_stale;

static uint32_t next_gen(void) { if (!++gen_ctr) ++gen_ctr; return gen_ctr; }

// bind_page's loop for one block (vk_sparse.c)
static void bind(uint64_t img, uint32_t i, Slot *want, uint32_t gen) {
    if (want == bound[i]) return;
    if (want) want->refs++;
    if (bound[i]) bound[i]->refs--;
    bound[i] = want;
    uint32_t old;
    if (want && stale_on && sparse_stale_claim(&want->own, img, i, gen, &old) && old < LAYERS * BLK &&
        bound[old] == want) {
        bound[old] = NULL;
        want->refs--;
        assert(want->refs > 0);
        n_stale++;
    }
}

// One MapVirtual request: virtual layer v onto ring entry r, `pages` pages from `first` (bulk when >= 32 pages).
static void map_layer(uint64_t img, int v, int r, int first, int pages) {
    uint32_t gen = stale_on && pages >= (int)SPARSE_STALE_BULK ? next_gen() : 0;
    for (int k = first; k < first + pages; k++) bind(img, (uint32_t)(v * BLK + k), &slots[r * BLK + k], gen);
}

static int windows(void) {   // 2 MiB stretches with at least one bound block: page-table units on the PS5
    int n = 0;
    for (int w = 0; w < LAYERS * BLK / WIN; w++)
        for (int k = 0; k < WIN; k++)
            if (bound[w * WIN + k]) { n++; break; }
    return n;
}
static int layers_bound(void) {
    int n = 0;
    for (int v = 0; v < LAYERS; v++)
        for (int k = 0; k < BLK; k++)
            if (bound[v * BLK + k]) { n++; break; }
    return n;
}
static void reset(void) { memset(slots, 0, sizeof slots), memset(bound, 0, sizeof bound), n_stale = 0; }

static int ring(int on, uint64_t img) {
    reset();
    stale_on = on;
    for (int v = 0; v < LAYERS; v++) map_layer(img, v, v % RING, 0, BLK);   // what the tour does, layer after layer
    return windows();
}

int main(void) {
    // the ring, off: every layer stays bound (the drain); on: 5 layers, the first 63 unbound as they were replaced
    int off = ring(0, 1);
    assert(layers_bound() == LAYERS && off == LAYERS * BLK / WIN);
    int on = ring(1, 1);
    assert(layers_bound() == RING && on == RING * BLK / WIN && n_stale == (LAYERS - RING) * BLK);
    for (int v = LAYERS - RING; v < LAYERS; v++)
        for (int k = 0; k < BLK; k++) assert(bound[v * BLK + k] == &slots[(v % RING) * BLK + k]);
    for (int s = 0; s < RING * BLK; s++) assert(slots[s].refs == 1);
    printf("ring: %d windows bound off, %d on\n", off, on);

    // a layer mapped again takes its pages back; the layer holding them now goes stale
    map_layer(1, 3, (LAYERS - 1) % RING, 0, BLK);
    assert(bound[3 * BLK] == &slots[((LAYERS - 1) % RING) * BLK] && !bound[(LAYERS - 1) * BLK]);

    // the image's first binds: aliases already mapped all stay (one generation); the next bulk request makes the first
    // owner stale, never the blocks of its own request
    reset();
    stale_on = 1;
    uint32_t g = next_gen();
    for (int v = 0; v < 3; v++)
        for (int k = 0; k < BLK; k++) bind(2, (uint32_t)(v * BLK + k), &slots[k], g);   // 3 layers on entry 0
    assert(layers_bound() == 3 && n_stale == 0 && slots[0].refs == 3);
    map_layer(2, 10, 0, 0, BLK);
    assert(n_stale == BLK && !bound[0] && bound[BLK] && bound[2 * BLK] && bound[10 * BLK]);

    // single-page requests (4 aliases of each page) never go stale, nor make another stale
    reset();
    for (int a = 0; a < 4; a++)
        for (int k = 0; k < 765; k++) map_layer(3, a, 0, k, 1);
    assert(n_stale == 0 && layers_bound() == 4 && slots[0].refs == 4);
    map_layer(3, 7, 0, 0, BLK);   // a bulk request after them: their owner was a small request, so none goes stale
    assert(n_stale == 0 && slots[0].refs == 5);

    // a part of a layer (under 32 pages) is not bulk: no stale even onto pages a bulk request bound, and it takes their
    // ownership, so a later bulk request makes stale only the page the small one did not touch (layer 0's page 31)
    reset();
    map_layer(4, 0, 1, 0, BLK);
    map_layer(4, 1, 1, 0, SPARSE_STALE_BULK - 1);
    assert(n_stale == 0 && bound[0] && bound[BLK]);
    map_layer(4, 2, 1, 0, SPARSE_STALE_BULK);
    assert(n_stale == 1 && bound[0] && !bound[SPARSE_STALE_BULK - 1] && bound[BLK] && bound[2 * BLK]);

    // a new image (new id) bound to slots an old image owned: its first bulk request claims them, nothing unbound
    reset();
    map_layer(5, 0, 2, 0, BLK);
    map_layer(6, 1, 2, 0, BLK);   // other image id, its block 1*BLK.. ; the old owner is image 5's
    assert(n_stale == 0 && bound[0] && bound[BLK]);

    // generation 0 is never a bulk claim, and the counter skips it when it wraps
    gen_ctr = UINT32_MAX;
    assert(next_gen() == 1);
    SparseOwner o = {9, 4, 7};
    uint32_t st = 12345;
    assert(!sparse_stale_claim(&o, 9, 5, 0, &st) && st == 12345 && o.gen == 0 && o.blk == 5);
    assert(!sparse_stale_claim(&o, 9, 6, 8, &st) && o.gen == 8);           // owner from a small request: not stale
    assert(sparse_stale_claim(&o, 9, 7, 9, &st) && st == 6 && o.blk == 7);   // older bulk owner of the same image
    assert(!sparse_stale_claim(&o, 9, 8, 9, &st) && o.blk == 7);           // same request: the first stays owner
    assert(!sparse_stale_claim(&o, 9, 7, 10, &st) && o.gen == 10);         // the same block again
    printf("ok\n");
    return 0;
}
"""


def test_sparse_stale(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    harness = tmp_path / "main.c"
    harness.write_text(HARNESS, encoding="utf-8")
    executable = tmp_path / "sparse_stale.exe"
    sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", f"-I{TEX}", str(harness), "-o", str(executable)]
    # Windows CI's clang links ASan but its runtime DLL is not on PATH, so the program cannot start (0xC0000135)
    if os.name == "nt" or subprocess.run([cc, *sanitize, *flags], capture_output=True, timeout=120).returncode:
        subprocess.run([cc, *flags], check=True, timeout=120)  # no sanitizer runtime: checks still run
    result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=120)
    assert result.returncode == 0, result.stdout + result.stderr
    assert result.stdout.rstrip().endswith("ok"), result.stdout
    print(result.stdout)
