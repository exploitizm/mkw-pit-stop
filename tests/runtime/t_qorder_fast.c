// MKW_QORDER_FAST (runtime/gfx/nvn/api/nvn_qorder.c) built with the real queue-order code and the back end, the
// recording copies and the platform stubbed. Randomized frames of three queues whose recordings wait for each other's
// event signals (and now and then for a CPU signal) go through nvn_qorder_submit as nvn_api_core.c submits them; every
// back-end call (submit, held submit, held fill, the ops before a wait) is folded into one hash of the bytes the replay
// would get, in order. test_qorder_fast.py runs it with MKW_QORDER_FAST=0, 1 and ab and asks for the same hash, and
// with MKW_QORDER_PARTS=0 for a different one (the hash sees the parts); T_BAD_PREFIX=1 gives a third of the
// recordings a size past their OP_END, which the fast way must notice (fallbacks) and walk, for the same hash. Prints: hash, back-end calls, held
// submissions, ops walked to find recording ends, prefixes that did not match.
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "nvn_qorder.c"

// ---- stubs: single-threaded, so the locks are nothing
void plat_mutex_lock(PlatMutex *m) { (void)m; }
void plat_mutex_unlock(PlatMutex *m) { (void)m; }
void *plat_realloc_wait(void *p, size_t n) { return realloc(p, n); }
uint64_t plat_now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static int ab_now;   // the B block (MKW_QORDER_FAST=ab): flips every few submits
int rt_ab(void) { return ab_now; }
const char *cfg_get(const char *key) { return getenv(key); }
int rt_knob(const char *name, const char *def) {
    char k[96];
    snprintf(k, sizeof k, "MKW_%s", name);
    const char *v = getenv(k);
    if (!v) v = def;
    return !strcmp(v, "ab") ? 2 : atoi(v) != 0;
}
void rt_log(const char *fmt, ...) { (void)fmt; }
void rt_fatal(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vfprintf(stderr, fmt, a);
    va_end(a);
    fputc('\n', stderr);
    abort();
}
uint32_t nvn_sub_sp_reports, nvn_sub_reports, nvn_sub_events, nvn_sub_waits;
static uint64_t submits;
uint64_t nvn_submit_count(void) { return submits; }

// A handle: 8 bytes of size (OP_BEGIN to OP_END), then OP_BEGIN, the ops, OP_END, as the runtime's copies are laid out
// for nvn_handle_span_bytes.
static uint64_t make_handle(const uint8_t *a, size_t na, const uint8_t *b, size_t nb) {
    size_t n = na + nb;
    uint8_t *m = calloc(1, 8 + 16 + n + 32);   // (32 zero bytes after OP_END: T_BAD_PREFIX's sizes point there)
    assert(m);
    uint64_t bytes = 16 + n;
    memcpy(m, &bytes, 8);
    op_hdr beg = {OP_BEGIN, 8}, end = {OP_END, 8};
    memcpy(m + 8, &beg, 8);
    if (na) memcpy(m + 16, a, na);
    if (nb) memcpy(m + 16 + na, b, nb);
    memcpy(m + 16 + n, &end, 8);
    return (uint64_t)(uintptr_t)(m + 8);
}
uint64_t nvn_stream_handle_open(size_t n, uint8_t **ops) {
    uint8_t *z = calloc(1, n + 1);
    uint64_t h = make_handle(z, n, NULL, 0);
    free(z);
    *ops = (uint8_t *)(uintptr_t)h + 8;
    return h;
}
void nvn_stream_handle_close(uint64_t h) { (void)h; }
// Recordings held by the order: freed at their last let-go if the game released them meanwhile, as nvn_api_cmd.c does
typedef struct { uint64_t h; int n, released; } Hold;
static Hold holds[256];
static Hold *hold_of(uint64_t h) {
    for (int i = 0; i < 256; i++)
        if (holds[i].n && holds[i].h == h) return &holds[i];
    return NULL;
}
void nvn_handle_hold(uint64_t h, int on) {
    Hold *o = hold_of(h);
    if (on && !o) {
        for (o = holds; o->n; o++) assert(o < holds + 255);
        *o = (Hold){h, 0, 0};
    }
    assert(o);
    o->n += on ? 1 : -1;
    if (!o->n && o->released) free((uint8_t *)(uintptr_t)h - 8);
}
// The event ops' offsets, as nvn_api_cmd.c lists them; T_NO_EVENTS: no list, the ops are walked
const uint32_t *nvn_handle_events(uint64_t h, uint32_t *n) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)h;
    uint32_t *v = calloc(4096, sizeof *v);
    assert(v);
    *n = 0;
    if (getenv("T_NO_EVENTS")) return free(v), NULL;
    for (const uint8_t *q = p; op_at(q)->op != OP_END; q += op_at(q)->size)
        if (op_at(q)->op == OP_SIGNAL_EVENT || op_at(q)->op == OP_WAIT_EVENT) assert(*n < 4096), v[(*n)++] = (uint32_t)(q - p);
    return v;
}
uint64_t nvn_handle_span_bytes(uint64_t h) {
    uint64_t b;
    memcpy(&b, (const uint8_t *)(uintptr_t)h - 8, 8);
    return b;
}

// ---- the replay's view: every back-end call folded into one FNV-1a hash, in order
static uint64_t hash = 1469598103934665603ull, calls, n_held;
static void fold(const void *p, size_t n) {
    for (size_t i = 0; i < n; i++) hash = (hash ^ ((const uint8_t *)p)[i]) * 1099511628211ull;
}
static int qa, qb, qc;   // three queue identities (nvn_qorder.c compares them only)
static volatile uint32_t evmem[8];
// The bytes the replay walks, OP_BEGIN to OP_END, with the pointers in them (an OP_QUEUE mark's queue, an event's
// memory) as small indexes: the same run in another process gets other addresses.
static void fold_handle(uint64_t h) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)h;
    for (int last = 0; !last; p += op_at(p)->size) {   // as the replay walks it: to the OP_END
        const op_hdr *o = op_at(p);
        assert(o->size >= 8 && !(o->size & 7));
        last = o->op == OP_END;
        uint8_t tmp[1024];
        assert(o->size <= sizeof tmp);
        memcpy(tmp, p, o->size);
        if (o->op == OP_QUEUE) {
            p_queue q;
            memcpy(&q, tmp + 8, sizeof q);
            q.id = q.id == (uintptr_t)&qa ? 1 : q.id == (uintptr_t)&qb ? 2 : q.id == (uintptr_t)&qc ? 3 : 99;
            memcpy(tmp + 8, &q, sizeof q);
        } else if (o->op == OP_SIGNAL_EVENT || o->op == OP_WAIT_EVENT) {
            p_signal_event e;
            memcpy(&e, tmp + 8, sizeof e);
            e.val = (volatile uint32_t *)(uintptr_t)(e.val - evmem);
            memcpy(tmp + 8, &e, sizeof e);
        }
        fold(tmp, o->size);
    }
}
static uint64_t be_submit(const uint64_t *h, int n) {
    calls++;
    fold("S", 1);
    for (int i = 0; i < n; i++) fold_handle(h[i]);
    return ++submits;
}
static intptr_t next_slot = 1;
static uint64_t be_submit_held(void **slot) {
    calls++, n_held++;
    *slot = (void *)next_slot++;
    fold("H", 1), fold(slot, sizeof *slot);
    return ++submits;
}
static void be_held_fill(void *slot, const uint64_t *h, int n) {
    calls++;
    fold("F", 1), fold(&slot, sizeof slot), fold(&n, sizeof n);
    for (int i = 0; i < n; i++) fold_handle(h[i]);
}
static GfxBackend be;
const GfxBackend *gfx_backend(void) { return &be; }

// ---- recordings
static uint32_t rng = 2463534242u;
static uint32_t rnd(uint32_t n) {
    rng ^= rng << 13, rng ^= rng >> 17, rng ^= rng << 5;
    return rng % n;
}
static uint8_t rec[1 << 20];
static size_t nrec;
static void put(uint32_t op, const void *pl, uint32_t n) {   // one op, its payload padded to 8
    uint32_t size = (uint32_t)(8 + ((n + 7) & ~7u));
    assert(nrec + size <= sizeof rec);
    op_hdr h = {op, size};
    memcpy(rec + nrec, &h, 8);
    memset(rec + nrec + 8, 0, size - 8);
    if (n) memcpy(rec + nrec + 8, pl, n);
    nrec += size;
}
static void filler(int ops) {   // ops the order passes through untouched (uniform updates of random sizes and bytes)
    uint8_t data[512];
    for (int i = 0; i < ops; i++) {
        uint32_t n = 16 + rnd(480);
        for (uint32_t k = 0; k < n; k++) data[k] = (uint8_t)rnd(256);
        put(OP_UPDATE_UB, data, n);
    }
}
static uint32_t evval[8];   // the value each event's last signal in submit order writes
static void sig(int e, uint32_t v) {
    p_signal_event s = {&evmem[e], NVN_EVENT_SIGNAL_MODE_WRITE, v};
    put(OP_SIGNAL_EVENT, &s, sizeof s);
}
static void wait_ev(int e, uint32_t v) {
    p_wait_event w = {&evmem[e], NVN_EVENT_WAIT_MODE_GEQUAL_WRAP, v};
    put(OP_WAIT_EVENT, &w, sizeof w);
}
static uint64_t end_rec(void) {
    uint64_t h = make_handle(rec, nrec, NULL, 0);
    static int bad = -1;
    if (bad < 0) bad = getenv("T_BAD_PREFIX") != NULL;
    if (bad && ((h >> 4) & 3) == 0) {   // a size past the OP_END (stale or foreign): the fast way must notice and walk
        uint64_t bytes = nvn_handle_span_bytes(h) + 16;
        memcpy((uint8_t *)(uintptr_t)h - 8, &bytes, 8);
    }
    nrec = 0;
    return h;
}

// The game may record over a handle as soon as its submit returns: the order must hold no pointer into it (ASan).
static void release(const uint64_t *h, int n) {
    for (int i = 0; i < n; i++) {
        Hold *o = hold_of(h[i]);
        if (o) o->released = 1;
        else free((uint8_t *)(uintptr_t)h[i] - 8);
    }
}

static void submit(const void *q, const uint64_t *h, int n) {   // as nvn_api_core.c's nvnQueueSubmitCommands
    nvn_sub_events = nvn_sub_waits = 0;
    for (int i = 0; i < n; i++) {
        Span s;
        const uint8_t *p = (const uint8_t *)nvn_op_next(nvn_op_first(h[i]));
        for (s.p = p; op_at(p)->op != OP_END; p += op_at(p)->size) {
            nvn_sub_events += op_at(p)->op == OP_SIGNAL_EVENT;
            nvn_sub_waits += op_at(p)->op == OP_WAIT_EVENT;
        }
    }
    void *fe, *slot;
    uint64_t pre;
    int pre_waits;
    if (!nvn_qorder_submit(q, h, n, &fe, &pre, &pre_waits)) {
        be_submit(h, n);
        release(h, n);
        return;
    }
    if (pre) be_submit(&pre, 1), fold(&pre_waits, sizeof pre_waits);
    be_submit_held(&slot);
    nvn_qorder_attach(fe, slot);
    release(h, n);
}

int main(int argc, char **argv) {
    int frames = argc > 1 ? atoi(argv[1]) : 400;
    const char *abv = getenv("MKW_QORDER_FAST");
    int flip = abv && !strcmp(abv, "ab");
    be.submit = be_submit, be.submit_held = be_submit_held, be.held_fill = be_held_fill;
    long sub_i = 0;
    for (int f = 0; f < frames; f++) {
        // A: the main queue's frame in stages; B: compute that waits for A's stage and hands back; C: a copy queue
        // waiting for B. Submitted in an order that leaves waits unmet at their submit (held, then let on).
        int stages = 1 + (int)rnd(3);
        uint64_t ha[4], hb[4], hc[2];
        int na = 0, nb = 0, nc = 0;
        for (int s = 0; s < stages; s++) {
            filler(4 + (int)rnd(40));
            sig(0, ++evval[0]);
            if (s) wait_ev(1, evval[1]);
            filler(2 + (int)rnd(30));
            ha[na++] = end_rec();
            filler((int)rnd(5));
            wait_ev(0, evval[0]);
            filler(3 + (int)rnd(20));
            sig(1, ++evval[1]);
            hb[nb++] = end_rec();
        }
        wait_ev(1, evval[1]);
        filler(2 + (int)rnd(10));
        sig(2, ++evval[2]);
        hc[nc++] = end_rec();
        int cpu = rnd(7) == 0;   // now and then a wait only the CPU meets
        if (cpu) {
            wait_ev(3, evval[3] + 1);
            filler(1 + (int)rnd(6));
            hc[nc++] = end_rec();
        }
        // submit order: B's first, then A's and C's interleaved, so B's waits are not met at its submit
        int ia = 0, ib = 0, ic = 0;
        while (ia < na || ib < nb || ic < nc) {
            if (flip && ++sub_i % 7 == 0) ab_now ^= 1;
            int pick = (int)rnd(3);
            if (pick == 0 && ib < nb) submit(&qb, &hb[ib++], 1);
            else if (pick == 1 && ia < na) {
                int k = ia + 1 < na && rnd(2) ? 2 : 1;   // two recordings in one submit at times
                submit(&qa, &ha[ia], k), ia += k;
            } else if (ic < nc && ia == na && ib == nb) submit(&qc, &hc[ic++], 1);
            else if (ia < na) submit(&qa, &ha[ia++], 1);
            else if (ib < nb) submit(&qb, &hb[ib++], 1);
            else submit(&qc, &hc[ic++], 1);
        }
        if (cpu) {
            evmem[3] = ++evval[3];
            nvn_event_cpu_signal(&evmem[3]);
        }
    }
    gfx_held_force();
    for (int i = 0; i < 256; i++) assert(!holds[i].n);   // every hold let go
    printf("hash %016llx calls %llu held %llu walked %llu fallback %llu\n", (unsigned long long)hash,
           (unsigned long long)calls, (unsigned long long)n_held, (unsigned long long)st_walked,
           (unsigned long long)st_fallback);
    return 0;
}
