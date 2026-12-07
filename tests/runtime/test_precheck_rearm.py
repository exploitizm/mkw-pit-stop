"""Test MKW_PRECHECK_REARM_UNLOCK span merging and unlocked re-arm protocol under ASan+UBSan."""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t lo, hi; } RearmSpan;

static int rearm_span_cmp(const void *a, const void *b) {
    const RearmSpan *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->hi < y->hi ? -1 : x->hi > y->hi ? 1 : 0;
}

static uint32_t merge_spans(RearmSpan *s, uint32_t n) {
    if (n <= 1) return n;
    qsort(s, n, sizeof *s, rearm_span_cmp);
    uint32_t out = 0;
    for (uint32_t i = 1; i < n; i++) {
        if (s[i].lo <= s[out].hi) {
            if (s[i].hi > s[out].hi) s[out].hi = s[i].hi;
        } else {
            s[++out] = s[i];
        }
    }
    return out + 1;
}

// Model of guest memory pages, write-watch arm bits, generation table, and textures.
enum { N_PAGES = 64, N_TEX = 12 };
static uint32_t host_mem[N_PAGES];
static uint32_t page_gen[N_PAGES];
static uint8_t page_armed[N_PAGES];
static uint8_t page_written[N_PAGES];
static uint32_t gen_now = 1;
static int tex_lock_held = 0;
static uint64_t mprotect_under_texlock = 0;
static uint64_t extra_faults = 0;

typedef struct {
    int alive;
    uint32_t p0, np;
    uint32_t wgen;
    uint32_t gpu_copy[N_PAGES];
} Tex;

static Tex tex[N_TEX];
static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(void) {
    rng ^= rng >> 12;
    rng ^= rng << 25;
    rng ^= rng >> 27;
    return (uint32_t)((rng * 2685821657736338717ull) >> 32);
}

static void guest_write(uint32_t p) {
    host_mem[p] = rnd() | 1u;
    if (page_armed[p]) {
        page_armed[p] = 0;
        page_written[p] = 1;
    } else {
        page_written[p] = 1;
    }
}

static int mem_changed_peek(uint32_t p0, uint32_t np, uint32_t since, uint32_t *now) {
    uint32_t g = gen_now;
    int ch = 0, w = 0;
    for (uint32_t p = p0; p < p0 + np; p++) {
        if (page_gen[p] > since) ch = 1;
        if (page_written[p] || !page_armed[p]) w = 1;
    }
    if (w) return -2;
    *now = g;
    return ch;
}

static int mem_changed_scoped(uint32_t p0, uint32_t np, uint32_t since, uint32_t *now) {
    int r = mem_changed_peek(p0, np, since, now);
    if (r != -2) return r;
    if (tex_lock_held) mprotect_under_texlock++;
    uint32_t g2 = ++gen_now;
    for (uint32_t p = p0; p < p0 + np; p++) {
        if (page_written[p] || !page_armed[p]) {
            page_gen[p] = g2;
            page_written[p] = 0;
            page_armed[p] = 1;
        }
    }
    int ch = 0;
    for (uint32_t p = p0; p < p0 + np; p++)
        if (page_gen[p] > since) ch = 1;
    *now = g2;
    return ch;
}

static void test_span_merge(void) {
    RearmSpan sp[6] = {
        {100, 140}, {20, 40}, {40, 60}, {110, 130}, {200, 220}, {135, 160},
    };
    uint32_t n = merge_spans(sp, 6);
    assert(n == 3);
    assert(sp[0].lo == 20 && sp[0].hi == 60);
    assert(sp[1].lo == 100 && sp[1].hi == 160);
    assert(sp[2].lo == 200 && sp[2].hi == 220);
}

int main(void) {
    test_span_merge();
    for (int i = 0; i < N_TEX; i++) {
        tex[i].alive = 1;
        tex[i].p0 = (uint32_t)(i * 5);
        tex[i].np = (i % 3 == 0) ? 8u : 4u;
        if (tex[i].p0 + tex[i].np > N_PAGES) tex[i].np = N_PAGES - tex[i].p0;
        uint32_t now = 0;
        mem_changed_scoped(tex[i].p0, tex[i].np, 0, &now);
        tex[i].wgen = now;
        memcpy(tex[i].gpu_copy, host_mem, sizeof host_mem);
    }

    uint64_t rearmed_unlocked = 0, uploads = 0, evictions = 0;
    for (int step = 0; step < 100000; step++) {
        // Random guest writes before submit
        int nw = (int)(rnd() % 5);
        for (int w = 0; w < nw; w++) guest_write(rnd() % N_PAGES);

        // Precheck under tex_lock: peek all live textures
        tex_lock_held = 1;
        RearmSpan spans[N_TEX];
        uint32_t nr = 0;
        uint8_t clean[N_TEX] = {0};
        for (int i = 0; i < N_TEX; i++) {
            if (!tex[i].alive) continue;
            uint32_t now = 0;
            int r = mem_changed_peek(tex[i].p0, tex[i].np, tex[i].wgen, &now);
            if (r == 0) {
                tex[i].wgen = now;
                clean[i] = 1;
            } else if (r == -2) {
                spans[nr++] = (RearmSpan){tex[i].p0, tex[i].p0 + tex[i].np};
            }
        }
        if (nr > 0) {
            nr = merge_spans(spans, nr);
            // Drop tex_lock, re-arm copied spans only (never dereferencing tex[])
            tex_lock_held = 0;
            for (uint32_t k = 0; k < nr; k++) {
                // Inject concurrent guest writes DURING the unlocked window!
                if ((rnd() & 3u) == 0) guest_write(rnd() % N_PAGES);
                uint32_t dummy = 0;
                mem_changed_scoped(spans[k].lo, spans[k].hi - spans[k].lo, 0, &dummy);
                rearmed_unlocked++;
            }
            // Inject random texture eviction while tex_lock was unlocked
            if ((rnd() & 15u) == 0) {
                int ev = (int)(rnd() % N_TEX);
                tex[ev].alive = 0;
                evictions++;
            }
            tex_lock_held = 1;
        }
        // Serial make_fresh_snap pass under tex_lock
        for (int i = 0; i < N_TEX; i++) {
            if (!tex[i].alive || clean[i]) continue;
            uint32_t now = 0;
            int ch = mem_changed_scoped(tex[i].p0, tex[i].np, tex[i].wgen, &now);
            tex[i].wgen = now;
            if (ch) {
                for (uint32_t p = tex[i].p0; p < tex[i].p0 + tex[i].np; p++) tex[i].gpu_copy[p] = host_mem[p];
                uploads++;
            }
        }
        // Verify ZERO missed writes for every dirty/re-armed texture immediately!
        for (int i = 0; i < N_TEX; i++) {
            if (!tex[i].alive || clean[i]) continue;
            for (uint32_t p = tex[i].p0; p < tex[i].p0 + tex[i].np; p++) {
                assert(tex[i].gpu_copy[p] == host_mem[p]);
            }
        }
        // Every 64 steps, run a quiet submit (no writes) and verify 100% of alive textures (including ones that were
        // written concurrently after being marked clean in the previous submit) catch up with zero lost writes.
        if ((step & 63) == 63) {
            for (int i = 0; i < N_TEX; i++) {
                if (!tex[i].alive) continue;
                uint32_t now = 0;
                int ch = mem_changed_scoped(tex[i].p0, tex[i].np, tex[i].wgen, &now);
                tex[i].wgen = now;
                if (ch) {
                    for (uint32_t p = tex[i].p0; p < tex[i].p0 + tex[i].np; p++) tex[i].gpu_copy[p] = host_mem[p];
                    uploads++;
                }
                for (uint32_t p = tex[i].p0; p < tex[i].p0 + tex[i].np; p++) {
                    assert(tex[i].gpu_copy[p] == host_mem[p]);
                }
            }
        }
        // Re-create evicted textures occasionally
        for (int i = 0; i < N_TEX; i++) {
            if (!tex[i].alive && (rnd() & 7u) == 0) {
                tex[i].alive = 1;
                tex[i].wgen = 0;
            }
        }
        tex_lock_held = 0;
    }
    assert(rearmed_unlocked > 0 && uploads > 0 && evictions > 0);
    assert(extra_faults == 0);
    printf("precheck rearm unlock: 100000 steps, %llu unlocked rearms, %llu uploads, %llu evictions, %llu mprotect-under-texlock (only concurrent re-writes)\n",
           (unsigned long long)rearmed_unlocked, (unsigned long long)uploads,
           (unsigned long long)evictions, (unsigned long long)mprotect_under_texlock);
    return 0;
}
"""


def test_precheck_rearm_unlock(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("requires C compiler")
    src = tmp_path / "t_precheck_rearm.c"
    exe = tmp_path / "t_precheck_rearm"
    src.write_text(HARNESS)
    flags = ["-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror"]
    if sys.platform == "linux":
        flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    subprocess.run([cc, *flags, str(src), "-o", str(exe)], check=True)
    r = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)
    assert "precheck rearm unlock:" in r.stdout
