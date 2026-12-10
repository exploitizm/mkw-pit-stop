// MKW_SHADOW_HOT / MKW_SHADOW_HOT_KEEP (runtime/gfx/vk/mem/vk_shadow_hot.h) on a model of the write watch: a protecting
// query re-arms the pool's pages (the game's next write to each faults once), a peek re-arms nothing and reports every
// unprotected page written. Run by test_shadow_hot.py (ASan + UBSan when available).
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "vk_shadow_hot.h"

// The rule before MKW_SHADOW_HOT_KEEP, as vk_mem_shadow.c had it (fork/main c12a5a05): the reference for keep = 0.
static void old_rule(uint8_t *hist, uint8_t *left, int peeked, int found, int hot_on) {
    if (peeked) {
        (*left)--;
        return;
    }
    *hist = (uint8_t)(*hist << 1 | (found ? 1 : 0));
    if (hot_on && __builtin_popcount(*hist) >= 4) *left = SHADOW_HOT_SYNCS, *hist = 0;
}

// A negative control: keeps a pool hot whatever its probe finds (never cools).
static void stuck_rule(uint8_t *hist, uint8_t *left, uint8_t *probe, int peeked, int found, int hot_on, int keep) {
    if (peeked) {
        if (--*left == 0) *probe = 1;
        return;
    }
    if (keep && *probe) {
        *probe = 0, *left = SHADOW_HOT_SYNCS, *hist = 0;
        return;
    }
    shadow_hot_after(hist, left, probe, 0, found, hot_on, keep);
}

typedef struct {
    int armed, written;   // the pool's pages as one: armed by the last protecting query; written since
    uint8_t hist, left, probe;
    long protects, peeks, faults, last_peek;
} Pool;

enum { RULE_NEW, RULE_OLD, RULE_STUCK };

// One sync: the game writes the pool (or not), then the shadow sync queries it.
static void sync_once(Pool *p, int game_writes, int keep, int rule, long t) {
    if (game_writes) {
        if (p->armed) p->faults++, p->armed = 0;
        p->written = 1;
    }
    int peek = shadow_hot_peeks(p->left, 1);
    int found;
    if (peek) {
        found = p->written || !p->armed;   // unprotected pages are reported written
        p->peeks++, p->last_peek = t;
    } else {
        found = p->written || !p->armed;
        p->armed = 1, p->written = 0, p->protects++;
    }
    if (rule == RULE_OLD) old_rule(&p->hist, &p->left, peek, found, 1);
    else if (rule == RULE_STUCK) stuck_rule(&p->hist, &p->left, &p->probe, peek, found, 1, keep);
    else shadow_hot_after(&p->hist, &p->left, &p->probe, peek, found, 1, keep);
}

// The game writes at every sync until stop (or never stops: stop < 0).
static Pool run(int keep, int rule, long syncs, long stop) {
    Pool p;
    memset(&p, 0, sizeof p);
    p.last_peek = -1;
    for (long t = 0; t < syncs; t++) sync_once(&p, stop < 0 || t < stop, keep, rule, t);
    return p;
}

// Cools: no peek more than two hot windows after the game stopped writing (the first probe still finds the pages it
// left unprotected during the window; the next one finds nothing).
static int cools(const Pool *p, long stop) { return p->last_peek < stop + 2 * (SHADOW_HOT_SYNCS + 1) + 1; }

int main(void) {
    // keep = 0 is the old rule exactly, for any pattern of writes (a xorshift sequence, 5,000 syncs).
    {
        Pool a, b;
        memset(&a, 0, sizeof a), memset(&b, 0, sizeof b);
        uint32_t x = 2463534242u;
        for (long t = 0; t < 5000; t++) {
            x ^= x << 13, x ^= x >> 17, x ^= x << 5;
            int w = (x & 7) < (t % 400 < 200 ? 7u : 2u);   // busy stretches and quiet ones
            sync_once(&a, w, 0, RULE_NEW, t);
            sync_once(&b, w, 0, RULE_OLD, t);
            assert(a.hist == b.hist && a.left == b.left && a.protects == b.protects && a.faults == b.faults);
        }
    }

    // The ring, written at every sync: 4 protecting syncs in 36 before, 1 in 33 with keep.
    const long N = 3300;
    Pool off = run(0, RULE_NEW, N, -1), on = run(1, RULE_NEW, N, -1);
    printf("ring over %ld syncs: re-arms %ld -> %ld, faults %ld -> %ld\n", N, off.protects, on.protects, off.faults,
           on.faults);
    assert(off.protects >= N * 4 / 36 - 4 && off.protects <= N * 4 / 36 + 4);
    assert(on.protects >= N / 33 - 4 && on.protects <= N / 33 + 4);
    assert(on.faults * 100 <= off.faults * 35);   // at least 65 % fewer faults
    assert(on.peeks + on.protects == N && off.peeks + off.protects == N);   // every sync still queries the pool

    // Writes stop: the pool cools within two windows with keep, and then every sync protects again (normal watch).
    for (long stop = 100; stop < 400; stop += 37) {
        Pool c = run(1, RULE_NEW, stop + 300, stop);
        assert(cools(&c, stop));
        assert(c.left == 0);
        Pool d = run(0, RULE_NEW, stop + 300, stop);
        assert(cools(&d, stop));
    }

    // Negative control: a rule that keeps a pool hot whatever its probe finds never cools, and the check sees it.
    Pool s = run(1, RULE_STUCK, 700, 200);
    assert(!cools(&s, 200));

    printf("shadow hot: ok\n");
    return 0;
}
