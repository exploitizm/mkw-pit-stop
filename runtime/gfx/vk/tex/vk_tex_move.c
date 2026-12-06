// MKW_TEX_MOVE: a texture the game moved to other storage keeps its image.
//
// Why: agl::TextureDataMgr compacts its texture heap. A move finalizes the texture's NVN textures and initializes them
// again over a copy of the same bytes, twice: over a 32 MiB staging area at the heap's end, then, at least 4 frames
// later, over a new block lower in the heap (1.0.0 main+0x4f96a8 / 0x4f98d8, 1.8.0 main+0xef4b0 / 0x4c4e00; decomp
// trials 7 and 8, 06/12/2026). Entries are keyed by storage address, so each hop made a new image, uploaded and
// transcoded it again (ASTC), armed its pages and released the old one. In a 1.0.0 Grand Prix capture with a real
// GPU (trial 7's R1, ~29,000 frames) 129,695 of the heap's 250,482 texture initializations were such hops (61,331
// into the staging area, 61,322 out of it, 7,042 other same-frame moves): ~4.4 a frame. In Knockout Tours the PS5
// made ~8,800 entries a minute (ko-churn1, 02/12/2026), which the governor alone did not explain.
//
// How: a released entry goes into a candidate index when its image is exactly its last upload: mirrored, uploaded,
// never written by the GPU (gpu_frame 0), no deferred upload, the hash of the storage taken just before that upload
// known (rhash of upload n_up, as MKW_REUP_SAME uses it), not low-detail (MKW_ASTC_LOD_FIRST), not sparse or bound.
// A new entry with the same descriptor and layout (the key without the address) whose storage hashes the same takes
// that entry instead of a new image: the entry is re-keyed to the new address, and published as a made entry
// (tex_made_publish): the write generation peeked before the hash, the hash as the upload's, its pages armed by
// MKW_ARM_DEFER's worker. A write to the new storage after that peek reads as written and uploads as usual. The image
// holds the very bytes the new storage holds, so nothing the GPU reads changes; uses of the old key still recorded
// make a new entry at the old address, as a released entry dropped by the cap does.
//
// Held: the release sweep destroyed candidates within 0.5-5 frames of their release (movecount1, PS5 Knockout rally,
// 06/12/2026: 28,019 released entries swept, 2,526 of 31,868 candidates matched), while the second hop comes at least
// 4 frames after the first. A candidate is kept from the sweep's count and memory caps (vk_tex_evict.c) for
// MV_HOLD_FRAMES while the candidates hold at most MV_HOLD_BYTES; running out of memory still takes it. Candidates came
// at ~0.8 a frame there, so the hold keeps a few MiB.
//
// MKW_TEX_MOVE: 0 (default) off; 1 on; "ab" on in the B blocks (the index is kept in both); "count" indexes and
// compares but never adopts (what it would take, for a census run). A line every 1,800 frames.
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "cfg.h"
#include "gfx.h"
#include "host.h"
#include "nvn_api.h"
#include "nvn_hmap.h"
#include "vk.h"
#include "vk_tex_internal.h"

enum { MV_BUCKETS = 4096, MV_ADOPT = 1, MV_AB = 2, MV_COUNT = 3, MV_HOLD_FRAMES = 10 };
#define MV_HOLD_BYTES (64ull << 20)
static uint64_t mv_bytes;   // the candidates' storage bytes (their images' size, about)
static int mv_mode = -1;
static Tex *mv_tab[MV_BUCKETS];
static uint32_t mv_n;
// per log window: indexed, left the index taken back at their own key, adopted (and bytes), lookups that found a
// candidate of the descriptor, of those the ones whose bytes differed, what "count" would have adopted
static uint64_t mv_indexed, mv_revived, mv_adopted, mv_adopted_bytes, mv_desc, mv_differ, mv_would, mv_would_bytes;
static uint64_t mv_left, mv_age_sum, mv_frame0, mv_left_young;

static int mode(void) {
    if (mv_mode < 0) {
        const char *s = cfg_get("MKW_TEX_MOVE");
        mv_mode = s && !strcmp(s, "count") ? MV_COUNT : rt_knob("TEX_MOVE", "0");
        if (mv_mode)
            rt_log("vk: textures the game moves keep their image (MKW_TEX_MOVE%s)",
                   mv_mode == MV_COUNT ? "=count: counted, not adopted" : mv_mode == MV_AB ? "=ab: in the B blocks" : "");
    }
    return mv_mode;
}

int tex_move_index_on(void) { return mode() != 0; }

int tex_move_adopting(void) {
    int m = mode();
    return m == MV_ADOPT || (m == MV_AB && rt_ab());
}

static uint64_t frame_now(void) { return __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED); }

// The key without the storage address: descriptor and layout (make_key zeroes the rest, so the bytes compare)
static const void *desc_of(const TexKey *k) { return &k->d; }
static size_t desc_len(void) { return sizeof(TexKey) - offsetof(TexKey, d); }
static uint64_t desc_hash(const TexKey *k) { return vk_texpre_hash(desc_of(k), desc_len()); }
static int same_desc(const TexKey *a, const TexKey *b) { return !memcmp(desc_of(a), desc_of(b), desc_len()); }

// Its image holds exactly the bytes its storage held before its last upload, and that hash is known.
static int adoptable(const Tex *e) {
    return e->released && e->pub.mirrored && e->uploaded && e->n_up && e->rhash_nup == e->n_up && !e->pub.gpu_owned &&
           !e->gpu_dirty && !e->cpu_newer && !e->gpu_frame && !e->gpu_seq && !e->up_pending && !e->lod_pending &&
           !e->init_deferred && !e->sparse && !e->pub.bound && !e->alias_src && !e->rb && !e->listed && !e->pin &&
           e->t.mem && e->t.L.size;
}

static void log_window(void) {
    uint64_t fr = frame_now();
    if (!mv_frame0) mv_frame0 = fr;
    if (fr < mv_frame0 + 1800) return;
    rt_log("vk: moved textures frames %llu-%llu (MKW_TEX_MOVE): %llu candidates indexed (%u now), %llu taken back at "
           "their own key, %llu left otherwise (mean %.1f frames indexed); lookups with a candidate of the descriptor "
           "%llu, bytes differed %llu; adopted %llu (%.1f MiB); %llu left within the %d-frame hold (%.1f MiB held now)",
           (unsigned long long)mv_frame0, (unsigned long long)fr, (unsigned long long)mv_indexed, mv_n,
           (unsigned long long)mv_revived, (unsigned long long)(mv_left - mv_revived - mv_adopted),
           mv_left ? (double)mv_age_sum / (double)mv_left : 0.0, (unsigned long long)mv_desc,
           (unsigned long long)mv_differ, (unsigned long long)mv_adopted, mv_adopted_bytes / 1048576.0,
           (unsigned long long)mv_left_young, MV_HOLD_FRAMES, mv_bytes / 1048576.0);
    if (mv_would)
        rt_log("vk: moved textures: %llu would have been adopted (%.1f MiB) (MKW_TEX_MOVE=count or the A blocks)",
               (unsigned long long)mv_would, mv_would_bytes / 1048576.0);
    mv_indexed = mv_revived = mv_adopted = mv_adopted_bytes = mv_desc = mv_differ = mv_would = mv_would_bytes = 0;
    mv_left = mv_age_sum = mv_left_young = 0, mv_frame0 = fr;
}

void tex_move_index(Tex *e) {
    if (!mode() || e->mv_in || !adoptable(e)) return;
    e->mv_dh = desc_hash(&e->key);
    Tex **b = &mv_tab[e->mv_dh & (MV_BUCKETS - 1)];
    e->mv_next = *b, *b = e;
    e->mv_in = 1, e->mv_frame = frame_now();
    mv_n++, mv_indexed++, mv_bytes += e->t.L.size;
    log_window();
}

void tex_move_unindex(Tex *e) {
    if (!e->mv_in) return;
    for (Tex **p = &mv_tab[e->mv_dh & (MV_BUCKETS - 1)]; *p; p = &(*p)->mv_next)
        if (*p == e) { *p = e->mv_next; break; }
    e->mv_in = 0, e->mv_next = NULL;
    uint64_t age = frame_now() - e->mv_frame;
    mv_n--, mv_left++, mv_age_sum += age, mv_bytes -= e->t.L.size;
    if (age < MV_HOLD_FRAMES) mv_left_young++;
}

int tex_move_held(const Tex *e) {
    return e->mv_in && frame_now() - e->mv_frame < MV_HOLD_FRAMES && mv_bytes <= MV_HOLD_BYTES;
}

void tex_move_revived(Tex *e) {
    if (e->mv_in) mv_revived++;
}

int tex_move_hashes(const TexKey *k, uint64_t *hs, int max) {
    if (!mv_n) return 0;
    uint64_t dh = desc_hash(k);
    int n = 0;
    for (Tex *c = mv_tab[dh & (MV_BUCKETS - 1)]; c && n < max; c = c->mv_next)
        if (c->mv_dh == dh && same_desc(&c->key, k) && adoptable(c)) hs[n++] = c->rhash;
    return n;
}

Tex *tex_move_take(const tex_t *t, const TexKey *k, uint32_t *g0, uint64_t *h, int have_h) {
    if (!mv_n || !t->mem || !t->L.size || !tex_mirrored(t)) return NULL;
    uint64_t dh = desc_hash(k);
    Tex *c = mv_tab[dh & (MV_BUCKETS - 1)];
    while (c && !(c->mv_dh == dh && same_desc(&c->key, k) && adoptable(c))) c = c->mv_next;
    if (!c) return NULL;
    // nothing live at the new address: a live entry there may be an alias source with the GPU's content (entry_of)
    for (Tex *p = entries_at(k->addr); p; p = p->next_at)
        if (!p->released) return NULL;
    mv_desc++;
    if (!have_h) *g0 = vk_mem_gen_peek(), *h = vk_texpre_hash(t->mem, t->L.size);   // the generation first
    while (c && !(c->mv_dh == dh && same_desc(&c->key, k) && adoptable(c) && c->rhash == *h)) c = c->mv_next;
    if (!c) {
        mv_differ++;
        log_window();
        return NULL;
    }
    if (!tex_move_adopting()) {
        mv_would++, mv_would_bytes += t->L.size;
        log_window();
        return NULL;
    }
    // out of the cache at its old key and address, as destroy_tex takes it out, but the image stays
    nvn_hm_del(&by_key, &c->key);
    Tex *head = nvn_hm_get(&by_addr, &c->key.addr);
    if (head == c) {
        if (c->next_at) nvn_hm_put(&by_addr, &c->key.addr, c->next_at);
        else nvn_hm_del(&by_addr, &c->key.addr);
    } else {
        for (Tex *p = head; p; p = p->next_at)
            if (p->next_at == c) { p->next_at = c->next_at; break; }
    }
    tex_gen_bump(c->key.addr);   // slots that resolved the old entry look it up again
    c->released = 0, nreleased--;
    rel_unlink(c);   // (tex_move_unindex)
    c->key = *k, c->t = *t, c->pub.addr = k->addr, c->next_at = NULL;
    c->arm_pending = 0;            // an arm job of the old address finds no entry at its key (arm_entry)
    c->shash = *h, c->shash_epoch = 0;   // (same_storage hashes again at its next untracked check)
    c->seen = submit_epoch;
    mv_adopted++, mv_adopted_bytes += t->L.size;
    log_window();
    return c;
}
