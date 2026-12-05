"""Check the texture slot table's pages (runtime/gfx/vk/tex/vk_tex_slot_pages.h), built alone with a counting calloc.

Why: the table grew by doubling one array, so at race load on the PS5 the slots asked for one contiguous 48 or 96 MiB
block the direct-memory heap no longer had (32-64 MiB in one piece, 300-520 MiB free in all): "out of memory for
texture slots" (05/12/2026). The pages must never ask for more than one page at once, keep every slot where it was
when another page is made (draw bindings and the prechecks hold TexSlot pointers), answer NULL for an id never
registered or out of range, and leave the table as it was when an allocation fails.

Run: uv run pytest tests/runtime/test_tex_slot_pages.py
"""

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

static size_t largest, n_calls;
static int fail_next;
static void *test_calloc(size_t n, size_t sz) {
    n_calls++;
    if (fail_next) { fail_next = 0; return NULL; }
    if (n * sz > largest) largest = n * sz;
    return calloc(n, sz);
}
#define calloc test_calloc
#include "vk_tex_slot_pages.h"
#undef calloc

typedef struct { void *ce; unsigned cgen, cepoch; unsigned char used, pad[184 - 8 - 8 - 1]; } Slot;   // TexSlot's size
_Static_assert(sizeof(Slot) == 184, "PS5 TexSlot size");

static SlotPages T;
#define AT(id) ((Slot *)slot_page_at(&T, (id), sizeof(Slot)))

int main(void) {
    assert(!AT(0) && !AT(1023) && !AT(-1) && !AT(1 << 20) && !AT(0x7fffffff));
    int made = -1;
    Slot *s0 = slot_page_make(&T, 5, sizeof(Slot), &made);
    assert(s0 && made == 1 && T.npages == 1 && T.top == 5);
    for (int i = 0; i < 184; i++) assert(((unsigned char *)s0)[i] == 0);   // zeroed
    s0->used = 1, s0->cgen = 77;
    assert(AT(5) == s0 && AT(0) && !AT(0)->used && AT(1023) && !AT(1024));
    assert(slot_page_make(&T, 6, sizeof(Slot), &made) == s0 + 1 && made == 0 && T.npages == 1);

    // what the GP benches reached: ids past 2^18 and 2^19, the doubling table's 48 and 96 MiB steps
    Slot *hi = slot_page_make(&T, 300000, sizeof(Slot), &made);
    Slot *top = slot_page_make(&T, (1 << 20) - 1, sizeof(Slot), &made);
    assert(hi && top && made == 1 && T.npages == 3 && T.top == (1 << 20) - 1);
    assert(AT(5) == s0 && s0->cgen == 77 && s0->used == 1);   // nothing moved
    assert(!AT(299000) && AT(300000) == hi && AT(299008) == hi - 992);   // 300000 & 1023 == 992
    assert(!slot_page_make(&T, 1 << 20, sizeof(Slot), &made) && !slot_page_make(&T, -3, sizeof(Slot), &made));

    // every id: no allocation larger than one page (184 KiB), 1,024 pages in all, each slot once
    for (int id = 0; id < (1 << 20); id++) {
        Slot *s = slot_page_make(&T, id, sizeof(Slot), &made);
        assert(s && AT(id) == s);
        s->cgen = (unsigned)id;
    }
    assert(T.npages == SLOT_NPAGES && largest == SLOT_PAGE * sizeof(Slot) && largest == 184u << 10);
    for (int id = 0; id < (1 << 20); id += 997) assert(AT(id)->cgen == (unsigned)id);
    assert(AT(5)->used == 1 && AT(5) == s0);

    // a failed page: NULL, the table as it was
    slot_pages_free(&T);
    assert(!AT(5) && T.npages == 0);
    fail_next = 1;
    assert(!slot_page_make(&T, 4096, sizeof(Slot), &made) && made == 0 && T.npages == 0 && !AT(4096));
    assert(slot_page_make(&T, 4096, sizeof(Slot), &made) && made == 1 && T.npages == 1);
    slot_pages_free(&T);
    printf("ok %zu pages made, largest allocation %zu bytes\n", n_calls, largest);
    return 0;
}
"""


def test_tex_slot_pages(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    harness = tmp_path / "main.c"
    harness.write_text(HARNESS, encoding="utf-8")
    executable = tmp_path / "tex_slot_pages.exe"
    subprocess.run(
        [cc, "-std=gnu11", "-O1", "-Wall", "-Werror", f"-I{TEX}", str(harness), "-o", str(executable)],
        check=True,
        timeout=60,
    )
    result = subprocess.run([str(executable)], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert result.stdout.startswith("ok"), result.stdout
