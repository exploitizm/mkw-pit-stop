// MKW_GPU=pdirect: the graphics back end over ProsperoDirect's NVN2 adapter (pdirect/nvn2.h), without Vulkan. PS5 only, and only in a build
// with that library (tools/ps5/build_game.py --pdirect, which defines MKW_PDIRECT).
//
// The op log is read in place: its records have the layout of pdirect/nvn2_oplog.h (checked below). The game's threads only queue;
// one worker thread owns the adapter and runs submissions, registrations and presents in the order they came. Each submission
// gets its fence value when it is queued. Memory the CPU can reach is used where it lies: backed and opened to the GPU when its
// pool is made. Pools in the GPU window and physical pools get memory of ProsperoDirect's.
//
// Settings: MKW_PDIRECT_PACK (/app0/game.pdpackz, else game.pdpack), MKW_PDIRECT_MISSING (/app0/logs/pdirect-missing.txt: shaders asked for but not in the pack),
// MKW_PDIRECT_LOG=1 (every pool).
#ifdef MKW_PDIRECT
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#include <unistd.h>

#include "ui/glyphs/glyphs.h"
#include "cfg.h"
#include "flight.h"
#include "gfx.h"
#include "hangwatch.h"
#include "host.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "pdirect/nvn2.h"
#include "pdirect_backend.h"
#include "sha256.h"
#include "gate_ops.h"

_Static_assert(sizeof(PdirectNvn2Tex) == sizeof(tex_t) && sizeof(PdirectNvn2View) == sizeof(view_t) && sizeof(PdirectNvn2SampPar) == sizeof(samp_par) &&
               sizeof(PdirectNvn2Prog) == sizeof(prog_t) && sizeof(PdirectNvn2CopyRegion) == sizeof(NVNcopyRegion) && sizeof(PdirectNvn2OpHdr) == sizeof(op_hdr) &&
               sizeof(PdirectNvn2OpSetRt) == sizeof(p_set_rt), "pdirect/nvn2_oplog.h and nvn_obj.h differ");
_Static_assert((int)PDIRECT_NVN2_OP_COUNT == (int)OP_COUNT_, "op codes differ");

enum { QUEUE = 16384, FENCES = 4096 };
enum { K_SUBMIT, K_PRESENT, K_TEXREG, K_SAMPREG, K_RELEASE, K_MAP };
typedef struct { int ready, n; uint64_t *h, submit_no; } Held;
typedef struct {
    int kind, n, id, has_view, crop[4], has_crop;
    uint64_t value, submit_no, at, called, put_at;
    uint64_t *h;
    Held *held;
    tex_t *tex;                     // TEXREG, RELEASE: a copy; PRESENT: the game's
    view_t view;
    samp_par samp;
    struct Mapping *map;            // MAP: n of them
} Item;
typedef struct Mapping { uint64_t guest, physical, size; } Mapping;
typedef struct { const pool_t *key; uint64_t lo, size; PdirectMem own; uint8_t kind, mapped; } Pool;
enum { POOL_SHARED, POOL_OWN, POOL_VIRTUAL, POOL_PHYSICAL };

static PdirectDevice dev;
static PdirectNvn2 *nvn2;
static int started, opened_minus_w;
static PlatMutex ql = PLAT_MUTEX_INIT, al = PLAT_MUTEX_INIT;           // the queue; the adapter (al is taken first where both are)
static PlatCond qcv = PLAT_COND_INIT;
// A broadcast is a call of the kernel even when nobody waits: with three for each submission, 6 % of the worker's time in a race. So the
// waiting are counted. All three under ql.
static int q_waiting;
static void q_wait(void) { q_waiting++, plat_cond_wait(&qcv, &ql), q_waiting--; }
static void q_wait_ns(uint64_t ns) { q_waiting++, plat_cond_wait_ns(&qcv, &ql, ns), q_waiting--; }
static void q_tell(void) { if (q_waiting) plat_cond_broadcast(&qcv); }
static Item q[QUEUE];
static uint32_t q_head, q_n;
static int busy;
static uint64_t queued, issued, done, presents_queued, presents_done, submit_done, frames;
static uint32_t fence_of[FENCES];                                       // of value % FENCES
static Pool *pools;
static int npools, cap_pools;
static uint64_t shared_bytes, own_bytes;

// ---- shaders ----
typedef struct { char magic[8]; uint32_t count, version; } PackHead;
typedef struct {
    uint8_t key[32];
    uint32_t stage, color_format, instance_rate, alpha_func, agcsh_off, agcsh_size, storage_off, storage_count;
    uint8_t cs_push_dwords, cs_uniforms, cs_storages, cs_textures, cs_images, has_task, cull, has_reads;   // has_reads: of a vertex shader, cs_push_dwords and cs_uniforms are the mask of the attributes it reads
} PackEntry;
_Static_assert(sizeof(PackEntry) == 72, "pdpack entry");
static int pack_fd = -1;
static PackEntry *entry;
static uint32_t entries, *entry_at, entry_cap, missing;

// The game leaves the state of attributes that the shader does not read as it was: that makes no other shader.
static int rate_fits(const PackEntry *e, uint32_t rate) {
    return !((e->instance_rate ^ rate) & (e->has_reads ? e->cs_push_dwords | (uint32_t)e->cs_uniforms << 8 : 0xffffffffu));
}
static uint32_t entry_hash(const uint8_t *key, uint32_t stage, uint32_t color, uint32_t alpha) {
    uint64_t h;
    memcpy(&h, key, 8);
    h = (h ^ (((uint64_t)color << 32) + stage * 0x9E3779B97F4A7C15ull + alpha * 0xBF58476D1CE4E5B9ull)) * 0x94D049BB133111EBull;
    return (uint32_t)(h >> 40);
}
static int read_at(void *to, uint64_t n, uint64_t at) {
    for (uint64_t k = 0; k < n;) {
        ssize_t r = pread(pack_fd, (char *)to + k, n - k, (off_t)(at + k));
        if (r <= 0) return 0;
        k += (uint64_t)r;
    }
    return 1;
}
// A pack for memory (PAGCZ01, from the library's tools/pdpack.py): every shader is a zstd block of all its variants, with one dictionary for all. It is kept
// whole, a sixth of the size: reading a shader from the drive when it is first drawn took 0.3 ms, and a race begins with 200 of them.
typedef struct { uint64_t at; uint32_t packed, whole; } PackBlock;
static uint8_t *pack;                                                    // NULL: a pack that is read from its file
static const uint32_t *pack_of;
static const PackBlock *pack_block;
static const uint8_t *pack_data;
static ZSTD_DDict *pack_dict;
static ZSTD_DCtx *pack_ctx;
static struct { uint8_t *at; uint32_t block, used; } unpacked[8];        // the last ones: a program's variants come together
static uint32_t unpacks;
static const uint8_t *unpack(uint32_t block) {                           // the worker alone
    int old = 0;
    for (int i = 0; i < 8; i++) {
        if (unpacked[i].at && unpacked[i].block == block) return unpacked[i].used = ++unpacks, unpacked[i].at;
        if (unpacked[i].used < unpacked[old].used) old = i;
    }
    const PackBlock *b = &pack_block[block];
    uint8_t *to = realloc(unpacked[old].at, b->whole);
    if (!to) rt_fatal("pdirect: out of memory (a shader)");
    if (ZSTD_decompress_usingDDict(pack_ctx, to, b->whole, pack_data + b->at, b->packed, pack_dict) != b->whole) rt_fatal("pdirect: the shader pack is damaged");
    unpacked[old].at = to, unpacked[old].block = block, unpacked[old].used = ++unpacks;
    return to;
}
static void pack_load(const char *path) {
    uint32_t h[6];
    const off_t size = lseek(pack_fd, 0, SEEK_END);
    if (size < (off_t)sizeof h || !(pack = malloc((size_t)size)) || !read_at(pack, (uint64_t)size, 0)) rt_fatal("pdirect: cannot read the shader pack %s", path);
    memcpy(h, pack, sizeof h), close(pack_fd), pack_fd = -1;
    const uint64_t n = h[2], blocks = h[4], from_of = sizeof h + n * sizeof(PackEntry), from_block = from_of + 4 * n, from_dict = from_block + blocks * sizeof(PackBlock), from_data = from_dict + h[5];
    if (h[3] != 1 || !n || n > 1u << 20 || from_data > (uint64_t)size) rt_fatal("pdirect: the shader pack %s is damaged", path);
    entry = (PackEntry *)(void *)(pack + sizeof h), entries = h[2], pack_of = (const uint32_t *)(const void *)(pack + from_of), pack_data = pack + from_data;
    PackBlock *b = malloc(blocks * sizeof *b);                           // in the file it need not lie at a multiple of 8
    if (!b) rt_fatal("pdirect: out of memory (shader pack)");
    memcpy(b, pack + from_block, blocks * sizeof *b), pack_block = b;
    for (uint32_t i = 0; i < n; i++)
        if (pack_of[i] >= blocks || (uint64_t)entry[i].agcsh_off + entry[i].agcsh_size > b[pack_of[i]].whole || entry[i].storage_off + (uint64_t)entry[i].storage_count * sizeof(PdirectNvn2Storage) > b[pack_of[i]].whole) rt_fatal("pdirect: the shader pack %s is damaged", path);
    for (uint64_t i = 0; i < blocks; i++) if (b[i].at + b[i].packed > (uint64_t)size - from_data) rt_fatal("pdirect: the shader pack %s is damaged", path);
    pack_dict = ZSTD_createDDict(pack + from_dict, h[5]), pack_ctx = ZSTD_createDCtx();
    if (!pack_dict || !pack_ctx) rt_fatal("pdirect: out of memory (shader pack)");
}
static void pack_open(void) {
    const char *path = cfg_get("MKW_PDIRECT_PACK");
    if (!path || !*path) path = access("/app0/game.pdpackz", R_OK) ? "/app0/game.pdpack" : "/app0/game.pdpackz";
    PackHead h;
    pack_fd = open(path, O_RDONLY);
    if (pack_fd < 0 || !read_at(&h, sizeof h, 0)) rt_fatal("pdirect: no shader pack at %s (MKW_PDIRECT_PACK)", path);
    if (!memcmp(h.magic, "PAGCZ01", 8)) pack_load(path);
    else if (memcmp(h.magic, "PAGCP01", 8) || !h.count || h.count > 1u << 20) rt_fatal("pdirect: no shader pack at %s (MKW_PDIRECT_PACK)", path);
    else if (!(entry = malloc(h.count * sizeof *entry)) || !read_at(entry, h.count * (uint64_t)sizeof *entry, sizeof h)) rt_fatal("pdirect: the shader pack %s is damaged", path);
    entries = h.count;
    for (entry_cap = 1024; entry_cap < entries * 2; entry_cap *= 2) {}
    if (!(entry_at = calloc(entry_cap, 4))) rt_fatal("pdirect: out of memory (shader pack)");
    for (uint32_t i = 0; i < entries; i++) {
        const PackEntry *e = &entry[i];
        uint32_t k = entry_hash(e->key, e->stage, e->color_format, e->alpha_func) & (entry_cap - 1);
        while (entry_at[k]) k = (k + 1) & (entry_cap - 1);
        entry_at[k] = i + 1;
    }
    rt_log("pdirect: %u shaders in %s", entries, path);
}
static void note_missing(const uint8_t *key, int stage, const PdirectNvn2Variant *v, int task) {
    static const char *const NAME[] = {"vs", "fs", "gs", "tcs", "tes", "cs", "task", "mesh"};
    const char *path = cfg_get("MKW_PDIRECT_MISSING");
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    missing++;
    rt_log("pdirect: no shader %s %s 0x%x 0x%x %u %d", hex, NAME[stage & 7], v->color_format, v->instance_rate, v->alpha_func, task);
    FILE *f = fopen(path && *path ? path : "/app0/logs/pdirect-missing.txt", "a");
    if (f) fprintf(f, "%s %s 0x%x 0x%x %u %d\n", hex, NAME[stage & 7], v->color_format, v->instance_rate, v->alpha_func, task), fclose(f);
}
// MKW_PDIRECT_WALK=KEY (diagnosis): the first digits of a shader's key. 60 frames after its first draw, each draw with it is written down with all
// it has bound; that memory, before the frame and after it, and those images go to /data/pagc/live.
static uint64_t frames, walk_first, walk_frame;
static const void *walk_code[64];
static int walk_codes;
static struct { const void *control; uint8_t key[4]; } walk_key[8192];
static int walk_keys;
static void walk_shader(const uint8_t *key, const void *control) {
    const char *w = cfg_get("MKW_PDIRECT_WALK");
    char hex[65];
    if (!w || !*w || walk_codes == 64) return;
    if (walk_keys < 8192) walk_key[walk_keys].control = control, memcpy(walk_key[walk_keys++].key, key, 4);
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", key[i]);
    if (!strncmp(hex, w, strlen(w))) walk_code[walk_codes++] = control;
}
static uint64_t key_ns, key_bytes, read_ns, read_bytes;                  // of loading shaders: finding their names, and reading them from the pack
static int shader(void *ctx, const PdirectNvn2Prog *prog, int stage, const PdirectNvn2Variant *v, PdirectNvn2Shader *out) {
    (void)ctx;
    int at = -1, task = 0;
    for (uint32_t i = 0; i < prog->nstage && i < 6; i++) {
        if (!prog->sd[i].control || !prog->sd[i].data) continue;
        const int s = nvn2_prog_stage_of((const uint8_t *)(uintptr_t)prog->sd[i].control);
        if (s == stage) at = (int)i;
        if (s == PDIRECT_NVN2_STAGE_TASK) task = 1;
    }
    if (at < 0) return -1;
    const uint8_t *control = (const uint8_t *)(uintptr_t)prog->sd[at].control, *code = (const uint8_t *)(uintptr_t)prog->sd[at].data;
    uint32_t size, from = 0, bytes = 0;
    uint8_t key[32];
    memcpy(&size, control + 0x44, 4);
    if (!size || size > 16u << 20) return 0;
    const uint64_t t0 = kern_now_ns();
    const uint32_t length = nvn2_prog_code_length(control, code, size);
    nvn2_prog_key(control, code, length, key), walk_shader(key, control);
    const uint64_t t1 = kern_now_ns();
    key_ns += t1 - t0, key_bytes += length;
    nvn2_prog_const_range(control, &from, &bytes);
    if ((uint64_t)from + bytes > size) bytes = 0;
    for (uint32_t cull = v->cull != 0, pass = 0; pass <= (uint32_t)(v->cull != 0); pass++, cull = 0)   // a pack without the one that culls: the plain one will do
    for (uint32_t k = entry_hash(key, (uint32_t)stage, v->color_format, v->alpha_func) & (entry_cap - 1); entry_at[k]; k = (k + 1) & (entry_cap - 1)) {
        const PackEntry *e = &entry[entry_at[k] - 1];
        if (e->stage != (uint32_t)stage || e->color_format != v->color_format || !rate_fits(e, v->instance_rate) || e->alpha_func != v->alpha_func || e->cull != cull || (stage == PDIRECT_NVN2_STAGE_MESH && e->has_task != task) || memcmp(e->key, key, 32)) continue;
        uint8_t *m = malloc(e->agcsh_size);
        PdirectNvn2Storage *st = e->storage_count ? malloc(e->storage_count * sizeof *st) : NULL;
        const uint8_t *whole = pack ? unpack(pack_of[e - entry]) : NULL;
        if (m && (st || !e->storage_count) && whole) memcpy(m, whole + e->agcsh_off, e->agcsh_size), e->storage_count ? (void)memcpy(st, whole + e->storage_off, e->storage_count * sizeof *st) : (void)0;
        else if (!m || !read_at(m, e->agcsh_size, e->agcsh_off) || (e->storage_count && (!st || !read_at(st, e->storage_count * sizeof *st, e->storage_off))))
            rt_fatal("pdirect: cannot read a shader from the pack");
        read_ns += kern_now_ns() - t1, read_bytes += e->agcsh_size;
        *out = (PdirectNvn2Shader){.agcsh = m, .size = e->agcsh_size, .constants = bytes ? code + from : NULL, .constant_bytes = bytes, .storage = st, .storage_count = e->storage_count,
                                   .cs_push_dwords = e->has_reads ? 0 : e->cs_push_dwords, .cs_uniforms = e->has_reads ? 0 : e->cs_uniforms, .cs_storages = e->cs_storages, .cs_textures = e->cs_textures, .cs_images = e->cs_images};
        return 1;
    }
    note_missing(key, stage, v, task);
    return 0;
}
static void line(void *ctx, const char *text) { (void)ctx, rt_log("pdirect: %s", text); }
static void parallel(void *ctx, void (*work)(void *arg, uint32_t i), void *arg, uint32_t count) { (void)ctx, pdirect_parallel(work, arg, count); }

// ---- memory ----
static Pool *pool_of(const pool_t *key) {
    for (int i = 0; i < npools; i++)
        if (pools[i].key == key) return &pools[i];
    return NULL;
}
static void check(PdirectResult r, const char *what) {
    static int said;
    if (r && said++ < 100) rt_log("pdirect: %s: %s (%s)", what, pdirect_result_name(r), dev.error);
}
static void start(void);
static uint64_t holding;                 // 1: a frame is done and waits for its time
static int hurry;                        // threads that wait for the worker. Both under ql
static uint64_t held_from, held_to; static int held_short;               // of the present under way, for pace_row
static uint64_t tr_held_ns;             // how long threads of the game waited for the worker, all but for presents and fences
static void drain(void) {               // until the worker has run all that is queued
    const uint64_t t0 = kern_now_ns();
    plat_mutex_lock(&ql);
    hurry++, q_tell();
    while (q_n || busy) q_wait();
    hurry--;
    plat_mutex_unlock(&ql);
    __atomic_fetch_add(&tr_held_ns, kern_now_ns() - t0, __ATOMIC_RELAXED);
}
// The guest's memory is mapped for the CPU alone. While the pages are held (backed and writable) the GPU gets access, too; the
// memory layer keeps it at every later change of protection (plat_mem_gpu_import).
static int gpu_access(uint64_t lo, uint64_t hi) {
#ifdef __PROSPERO__
    int sceKernelMprotect(const void *address, size_t bytes, int protection);
    lo &= ~0x3fffull, hi = (hi + 0x3fff) & ~0x3fffull;
    const int rc = sceKernelMprotect((const void *)(uintptr_t)lo, hi - lo, 0x33);   // CPU and GPU, read and write
    if (rc) rt_log("pdirect: no GPU access to %#llx+%#llx: %#x", (unsigned long long)lo, (unsigned long long)(hi - lo), (unsigned)rc);
    return !rc;
#else
    return (void)lo, (void)hi, 1;
#endif
}
// The GPU is about to use a part of a pool for the first time: from now on it has memory, which stays.
static int guest_needed(void *ctx, uint64_t lo, uint64_t size) {
    (void)ctx;
    mem_thaw(lo, size);
    mem_commit_range(lo, size);
    if (!plat_mem_back_hold_as(lo, size, PLAT_BACK_IMPORT)) return 0;
    plat_mem_gpu_import(lo, size, 1);
    const int ok = gpu_access(lo, lo + size);
    plat_mem_back_release(lo, size);
    if (ok) shared_bytes += size;
    return ok;
}
static int pd_pool_init(pool_t *p) {
    start();
    Pool n = {.key = p, .lo = (uintptr_t)p->mem, .size = p->size};
    const int physical = (p->flags & NVN_MEMORY_POOL_FLAGS_PHYSICAL) != 0, window = nvn_gpu_only(n.lo);
    if (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) n.kind = POOL_VIRTUAL;
    else if ((p->flags & NVN_MEMORY_POOL_FLAGS_GPU_NO_ACCESS) && !physical) return 1;
    else if (physical) n.kind = POOL_PHYSICAL;                           // its pages exist only as parts of sparse images, which bring their own memory
    else n.kind = window ? POOL_OWN : POOL_SHARED;
    if (cfg_get("MKW_PDIRECT_LOG")) rt_log("pdirect: pool %#llx+%#llx flags %#x kind %d", (unsigned long long)n.lo, (unsigned long long)n.size, p->flags, n.kind);
    const uint64_t t0 = kern_now_ns();
    plat_mutex_lock(&al);
    __atomic_fetch_add(&tr_held_ns, kern_now_ns() - t0, __ATOMIC_RELAXED);
    PdirectResult r = PDIRECT_OK;
    if (n.kind == POOL_OWN) {
        r = pdirect_mem_alloc(&dev, PDIRECT_HEAP_MAIN, (n.size + 0xffff) & ~0xffffull, 65536, &n.own);
        if (!r) r = pdirect_nvn2_map(nvn2, n.lo, n.size, n.own.cpu, n.own.gpu, !(p->flags & NVN_MEMORY_POOL_FLAGS_CPU_CACHED));
        if (!r) own_bytes += n.size, n.mapped = 1;
    } else if (n.kind == POOL_SHARED) {
        const uint64_t lo = n.lo & ~0xfffull, hi = (n.lo + n.size + 0xfff) & ~0xfffull;   // no more than the pool: a thread's stack may lie next to it
        r = pdirect_nvn2_map(nvn2, lo, hi - lo, (void *)(uintptr_t)lo, lo, PDIRECT_NVN2_MAP_LAZY | (p->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS ? PDIRECT_NVN2_MAP_GPU_ONLY : 0));
        if (!r) n.mapped = 1;
    }
    if (r) rt_log("pdirect: pool %#llx+%#llx flags %#x: %s (%s)", (unsigned long long)n.lo, (unsigned long long)n.size, p->flags, pdirect_result_name(r), dev.error);
    if (npools == cap_pools) {
        cap_pools = cap_pools ? cap_pools * 2 : 256;
        if (!(pools = realloc(pools, (size_t)cap_pools * sizeof *pools))) rt_fatal("pdirect: out of memory (pools)");
    }
    pools[npools++] = n;
    plat_mutex_unlock(&al);
    return 1;
}
static void pd_pool_fini(pool_t *p) {
    if (!started) return;
    NVN_BLOCKING();
    drain();
    plat_mutex_lock(&al);
    Pool *n = pool_of(p);
    if (n) {
        if (n->mapped) {
            check(pdirect_nvn2_finish(nvn2), "waiting for a pool");
            pdirect_nvn2_unmap(nvn2, n->kind == POOL_SHARED ? n->lo & ~0xfffull : n->lo);
        }
        if (n->kind == POOL_OWN && n->mapped) check(pdirect_mem_retire(&dev, &n->own, (PdirectFence){dev.submitted}), "a pool's memory"), own_bytes -= n->size;
        if (n->kind == POOL_SHARED && n->mapped) {
            const uint64_t lo = n->lo & ~0xfffull, hi = (n->lo + n->size + 0xfff) & ~0xfffull;
            int shared = 0;                                             // a page at the edge may belong to a neighbour, too
            for (int i = 0; i < npools; i++) shared |= &pools[i] != n && pools[i].kind == POOL_SHARED && pools[i].lo < hi && lo < pools[i].lo + pools[i].size;
            if (!shared) plat_mem_gpu_import(lo, hi - lo, 0);
        }
        *n = pools[--npools];
    }
    plat_mutex_unlock(&al);
}
// In the order of the queue: the old pages serve what was submitted before. The game's thread waits for nothing: while it drives it asks
// for new ground every few frames, and to wait until all before was recorded took it up to a frame each time.
static uint64_t put(Item *it);
static void map_virtual(const Mapping *m, int n) {
    for (int i = 0; i < n; i++) {
        check(pdirect_nvn2_map_virtual(nvn2, m[i].guest, m[i].physical, m[i].size), "MapVirtual");
        static uint64_t mib[2], calls[2]; static int told;
        const int large = m[i].size >= 2 << 20;
        mib[large] += m[i].size, calls[large]++;
        if (!told++ || told % 2000 == 0) rt_log("pdirect: virtual maps so far: %llu of 2 MiB and more, %llu MiB; %llu smaller, %llu MiB", (unsigned long long)calls[1], (unsigned long long)(mib[1] >> 20), (unsigned long long)calls[0], (unsigned long long)(mib[0] >> 20));
    }
}
static int pd_map_virtual(pool_t *v, int n, const void *requests) {
    const nvn_mapping_t *r = requests;
    if (n <= 0) return 1;
    Mapping *m = malloc((size_t)n * sizeof *m);
    if (!m) rt_fatal("pdirect: out of memory (mappings)");
    for (int i = 0; i < n; i++) {
        const pool_t *ph = (const pool_t *)(const void *)r[i].physical_pool;
        m[i] = (Mapping){(uintptr_t)v->mem + (uint64_t)r[i].virtual_offset, ph ? (uintptr_t)ph->mem + (uint64_t)r[i].physical_offset : 0, r[i].size};
    }
    Item it = {.kind = K_MAP, .n = n, .map = m};
    put(&it);
    return 1;
}

// What the CPU wrote to textures since the last submission: write watching, over the storage of registered textures the CPU can reach.
typedef struct { uint64_t lo, hi; } Range;
static Range *watch;
static int nwatch, cap_watch, watch_sorted;
uint64_t prot_watch_news(void);
void prot_watch_hot_slow(uint32_t n);
void prot_watch_tick(void);
int prot_watch_dirty(uint64_t addr, uint64_t n);
void prot_watch_unprotect_and_mark(uint64_t addr, uint64_t n);
static uint64_t watch_calm_ns, watch_calm, watch_scan_ns, watch_looks, watch_hits, watch_ns, watch_pages, worked_ns, submit_cpu_ns;
static void watch_add(void *ctx, uint64_t at, uint64_t bytes) {
    const uint64_t lo = at & ~0x3fffull, hi = (at + bytes + 0x3fff) & ~0x3fffull;
    (void)ctx;
    if (!at || hi <= lo || nvn_gpu_only(lo)) return;
    const pool_t *p = nvn_pool_find((uintptr_t)at, 1);
    if (!p || (p->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_PHYSICAL))) return;
    if (nwatch == cap_watch) {
        cap_watch = cap_watch ? cap_watch * 2 : 1024;
        if (!(watch = realloc(watch, (size_t)cap_watch * sizeof *watch))) rt_fatal("pdirect: out of memory (watch)");
    }
    watch[nwatch++] = (Range){lo, hi}, watch_sorted = 0;
}
// MKW_PDIRECT_TRACE: whose storage it was that many pages were written of at once.
static Range told_range;
static int told_n;
static void tell_image(void *ctx, const PdirectNvn2Tex *t, uint64_t bytes, uint32_t format, uint32_t idle, int released) {
    (void)ctx;
    if (t->mem >= told_range.hi || t->mem + t->L.size <= told_range.lo || told_n++ >= 6) return;
    rt_log("pdirect:   %#llx + %llu KiB, format %#x as %u, %d x %d x %d, flags %#x, holds %llu KiB, unused for %u submissions, released %d", (unsigned long long)t->mem, (unsigned long long)(t->L.size >> 10), t->d.format, format,
           t->d.width, t->d.height, t->d.depth, t->d.flags, (unsigned long long)(bytes >> 10), idle, released);
}
static void watch_tell(uint64_t all, uint64_t most, int at) {
    static int on = -1, told;
    if (on < 0) on = cfg_get("MKW_PDIRECT_TRACE") && *cfg_get("MKW_PDIRECT_TRACE") != '0';
    if (!on || frames < 3000 || told++ >= 60) return;
    told_range = watch[at], told_n = 0;
    rt_log("pdirect: burst at frame %llu: %llu pages of 4 KiB written, %llu of them in %#llx + %llu KiB", (unsigned long long)frames, (unsigned long long)all, (unsigned long long)most, (unsigned long long)told_range.lo,
           (unsigned long long)((told_range.hi - told_range.lo) >> 10));
    pdirect_nvn2_list_images(nvn2, tell_image, NULL);
}
static int by_lo(const void *a, const void *b) { const Range *x = a, *y = b; return (x->lo > y->lo) - (x->lo < y->lo); }
// MKW_PDIRECT_IDLE=N (0: off; 60 was measured): textures no submission used for longer than N of them are not watched, nor those the game released. The game
// streams new ones into their memory, and each page of it that is still read-only costs a fault (50 us): their next use compares instead.
void prot_watch_open(uint32_t faults);                                   // MKW_PDIRECT_OPEN (8; 0: off): after so many faults in 2 MiB the next opens the rest of them
uint64_t prot_watch_opened(void);
void prot_watch_run(uint32_t pages);                                     // MKW_PDIRECT_RUN (4): pages a row of faults makes writable at once, at most
static int watch_idle = -1;
static Range *was_watched;
static int nwas;
static uint64_t let_go_ns, let_go, let_go_bytes;
static void watch_anew(void) {
    if (watch_sorted) {                                                  // else was_watched is still to be compared
        Range *r = realloc(was_watched, (size_t)(nwatch + 1) * sizeof *r);
        if (r) was_watched = r, memcpy(r, watch, (size_t)nwatch * sizeof *r), nwas = nwatch;
    }
    nwatch = 0, pdirect_nvn2_list_watched(nvn2, (uint32_t)watch_idle, watch_add, NULL), watch_sorted = 0;
}
static void watch_let_go(void) {                                         // what was watched and is not any longer: writable again, in one go
    const uint64_t t0 = kern_now_ns();
    int k = 0;
    for (int i = 0; watch_idle && i < nwas; i++) {
        uint64_t at = was_watched[i].lo;
        const uint64_t end = was_watched[i].hi;
        while (k < nwatch && watch[k].hi <= at) k++;
        for (int j = k; at < end; j++) {
            const uint64_t stop = j < nwatch && watch[j].lo < end ? watch[j].lo : end;
            if (stop > at) prot_watch_unprotect_and_mark(at, stop - at), let_go++, let_go_bytes += stop - at;
            if (stop == end) break;
            at = watch[j].hi > at ? watch[j].hi : at;
        }
    }
    nwas = 0, let_go_ns += kern_now_ns() - t0;
}
static void watch_look(uint64_t put_at) {                                // put_at: when the game submitted what is recorded next
    enum { HOTS = 4096 };
    static uint64_t page[4096], looked, hot[HOTS], news_was;
    static uint32_t hots = HOTS;
    const uint64_t news = prot_watch_news();                             // before anything is looked at
    const uint64_t t0 = kern_now_ns();
    if (watch_sorted && put_at && put_at < looked) return;               // the last look came later and saw all that it wrote for this
    looked = t0, watch_looks++;
    // Textures come and go, and the game uses the memory of those that went for other things: every write there would cost a fault.
    // So the list is made anew after a burst of writes: the library leaves out what has to be read again anyway.
    static uint64_t listed;
    static int burst;
    if (watch_idle < 0) watch_idle = cfg_get("MKW_PDIRECT_IDLE") ? atoi(cfg_get("MKW_PDIRECT_IDLE")) : 0, prot_watch_run(cfg_get("MKW_PDIRECT_RUN") ? (uint32_t)atoi(cfg_get("MKW_PDIRECT_RUN")) : 4), prot_watch_open(cfg_get("MKW_PDIRECT_OPEN") ? (uint32_t)atoi(cfg_get("MKW_PDIRECT_OPEN")) : 8);
    if (watch_looks - listed >= (watch_idle ? 48 : 512) || (burst && watch_looks - listed >= 8)) watch_anew(), listed = watch_looks, burst = 0;
    if (!watch_sorted) {
        int k = 0;
        qsort(watch, (size_t)nwatch, sizeof *watch, by_lo);
        for (int i = 0; i < nwatch; i++)
            if (k && watch[i].lo <= watch[k - 1].hi) { if (watch[i].hi > watch[k - 1].hi) watch[k - 1].hi = watch[i].hi; }
            else watch[k++] = watch[i];
        nwatch = k, watch_sorted = 1, watch_let_go();
    } else if (news == news_was && hots < HOTS) {                        // only pages that are written all the time were left writable
        for (uint32_t i = 0; i < hots; i++)
            if (prot_watch_dirty(hot[i], 4096)) pdirect_nvn2_guest_written(nvn2, hot[i], 4096);
        watch_calm++, watch_calm_ns += kern_now_ns() - t0, watch_ns += kern_now_ns() - t0;
        return;
    }
    if (watch_looks == 1) prot_watch_hot_slow(cfg_get("MKW_PDIRECT_HOT") ? (uint32_t)atoi(cfg_get("MKW_PDIRECT_HOT")) : 8);
    prot_watch_tick();
    news_was = news, hots = 0;
    uint64_t all = 0, most = 0;
    int most_at = 0;
    for (int i = 0; i < nwatch; i++) {
        const uint64_t t1 = kern_now_ns();
        const uint64_t n = plat_mem_written(watch[i].lo, watch[i].hi - watch[i].lo, page, 4096, 1);
        watch_scan_ns += kern_now_ns() - t1;
        if (n == UINT64_MAX || n >= 4096) { hots = HOTS, pdirect_nvn2_guest_written(nvn2, watch[i].lo, watch[i].hi - watch[i].lo); continue; }
        for (uint64_t k = 0; k < n; k++) {
            pdirect_nvn2_guest_written(nvn2, page[k], 4096);
            if (hots < HOTS) hot[hots++] = page[k];
        }
        watch_pages += n, watch_hits += n != 0, all += n;
        if (n > most) most = n, most_at = i;
    }
    if (all >= 256) burst = 1;                                           // 64 pages of 16 KiB
    if (all >= 512) watch_tell(all, most, most_at);
    watch_ns += kern_now_ns() - t0;
}

// MKW_PDIRECT_TRACE=1 (diagnosis): one row for each frame of what may hold it up, in 0.1 ms or as a count, 40 frames a line.
static uint64_t tr_fence_ns, tr_ready_ns, tr_prior_ns;
static uint64_t tr_issue_ns, tr_over_ns;                                // of the first: until the worker had sent it; that the thread slept longer than it asked for
uint64_t prot_watch_faults(int reset);
static uint64_t tr_faults(void) { return prot_watch_faults(0); }
static void trace_row(uint64_t frame, const PdirectNvn2Stats *s, uint64_t cpu, uint64_t worked, uint64_t put_at) {
    static int on = -1, n;
    enum { COLS = 14 };
    static uint64_t w[COLS];
    static char line[2400];
    static int at;
    if (on < 0) on = cfg_get("MKW_PDIRECT_TRACE") && *cfg_get("MKW_PDIRECT_TRACE") != '0';
    if (!on) return;
    const uint64_t now = kern_now_ns(), v[COLS] = {put_at, now, __atomic_load_n(&tr_fence_ns, __ATOMIC_RELAXED), __atomic_load_n(&tr_ready_ns, __ATOMIC_RELAXED), __atomic_load_n(&tr_prior_ns, __ATOMIC_RELAXED),
                                                 worked, cpu, s->gpu_ns, s->draws, tr_faults(), __atomic_load_n(&tr_held_ns, __ATOMIC_RELAXED) / 100000, watch_pages,
                                                 __atomic_load_n(&tr_issue_ns, __ATOMIC_RELAXED) / 100000, __atomic_load_n(&tr_over_ns, __ATOMIC_RELAXED) / 100000};
    if (w[0]) {
        for (int i = 0; i < COLS; i++) at += snprintf(line + at, sizeof line - (size_t)at, "%llu%c", (unsigned long long)(i < 8 ? (v[i] - w[i]) / 100000 : v[i] - w[i]), i < COLS - 1 ? ',' : ' ');
        if (++n == 30) rt_log("pdtrace %llu: %s", (unsigned long long)frame, line), n = 0, at = 0;
    }
    memcpy(w, v, sizeof w);
}

// MKW_PDIRECT_TRACE=1: of each present, in 0.1 ms from the put of the one before: called, put, its time, when the worker held it and let it go
// (s: before its time, since somebody waited), when it was done; and 1 if no display buffer is free then.
static void pace_row(uint64_t frame, const Item *it) {
    static uint64_t was;
    static char line[1800];
    static int at, n, on = -1;
    if (on < 0) on = cfg_get("MKW_PDIRECT_TRACE") && *cfg_get("MKW_PDIRECT_TRACE") != '0';
    if (!on) return;
#define REL(x) ((x) ? (long long)((int64_t)((x) - was) / 100000) : 0ll)
    if (was) at += snprintf(line + at, sizeof line - (size_t)at, "%lld,%lld,%lld,%lld,%lld%s,%lld,%lld ", REL(it->called), REL(it->put_at), REL(it->at), REL(held_from), REL(held_to), held_short ? "s" : "", REL(kern_now_ns()), (long long)!pdirect_display_ready(&dev, 0));
#undef REL
    was = it->put_at;
    if (++n == 30) rt_log("pdpace %llu: %s", (unsigned long long)frame, line), n = 0, at = 0;
}

// ---- the worker ----
typedef struct { struct { uint32_t count, idle, released; uint64_t bytes, idle_bytes; } of[6]; const PdirectNvn2Tex *big[256]; uint64_t bytes[256]; } Census;
static void census_add(void *ctx, const PdirectNvn2Tex *t, uint64_t bytes, uint32_t format, uint32_t idle, int released) {
    Census *c = ctx;
    const PdirectFormatInfo f = pdirect_format_info(format);
    const int astc = t->d.format >= 0x79 && t->d.format <= 0x94, k = f.depth || f.stencil ? 0 : t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE ? 1 : astc ? f.bytes == 8 ? 2 : f.bytes == 16 ? 3 : 4 : 5;
    if (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) rt_log("pdirect: sparse image at %#llx, format %#x, %d x %d x %d: %llu MiB of pages, unused for %u submissions, released %d", (unsigned long long)t->mem, t->d.format, t->d.width, t->d.height, t->d.depth, (unsigned long long)(bytes >> 20), idle, released);
    c->of[k].count++, c->of[k].bytes += bytes, c->of[k].released += (uint32_t)released;
    if (idle > 600) c->of[k].idle++, c->of[k].idle_bytes += bytes;
    int at = 255;
    if (bytes <= c->bytes[at]) return;
    while (at && c->bytes[at - 1] < bytes) c->big[at] = c->big[at - 1], c->bytes[at] = c->bytes[at - 1], at--;
    c->big[at] = t, c->bytes[at] = bytes;
}
static void census(void) {
    static const char *const NAME[] = {"depth", "targets", "ASTC as BC1", "ASTC as BC7", "ASTC as RGBA8", "other"};
    static Census c;
    memset(&c, 0, sizeof c);
    pdirect_nvn2_list_images(nvn2, census_add, &c);
    for (int i = 0; i < 6; i++)
        rt_log("pdirect: images: %s: %u, %llu MiB; unused for 600 submissions %u, %llu MiB; released %u", NAME[i], c.of[i].count, (unsigned long long)(c.of[i].bytes >> 20), c.of[i].idle, (unsigned long long)(c.of[i].idle_bytes >> 20), c.of[i].released);
    if (cfg_get("MKW_PDIRECT_LOG"))
        for (int i = 0; i < 256 && c.big[i]; i++) {
            const PdirectNvn2TexDesc *d = &c.big[i]->d;
            rt_log("pdirect: image %d: %llu KiB at %#llx, storage %llu KiB, format %#x, target %d, %d x %d x %d, %d levels, %d samples, flags %#x", i, (unsigned long long)(c.bytes[i] >> 10), (unsigned long long)c.big[i]->mem,
                   (unsigned long long)(c.big[i]->L.size >> 10), d->format, d->target, d->width, d->height, d->depth, d->levels, d->samples, d->flags);
        }
}
// How long after the game handed a submission over its commands were with the GPU. The game rewrites some buffers a frame later.
static uint64_t lag_sum, lag_n, lag_most, lag_over;
static int count_queued = 1;                                                          // MKW_PDIRECT_OFF 512: a present that waits for the screen leaves out the ones before it that are still queued
// MKW_PDIRECT_SPANS=N (measurement): GPU time of each pass and dispatch of every Nth frame, a line for every 20 of them. The GPU is idle before and after such
// a frame, since only then can its times be read. As MKW_PASS_TIMING of vk_passtime.c: passes by size, dispatches by program.
static int spans_every(void) {
    static int n = -1;
    if (n < 0) n = cfg_get("MKW_PDIRECT_SPANS") ? atoi(cfg_get("MKW_PDIRECT_SPANS")) : 0;
    return n;
}
static struct { PdirectNvn2Span s; uint64_t n; } sp_sum[256];
static int sp_n, sp_on, sp_frames;
static void spans_timed(void *ctx, const PdirectNvn2Span *s, uint32_t count) {
    (void)ctx;
    for (uint32_t i = 0; sp_on && i < count; i++) {
        const uint64_t id = s[i].kind == PDIRECT_NVN2_SPAN_PASS ? 0 : s[i].id;
        int k = 0;
        while (k < sp_n && (sp_sum[k].s.kind != s[i].kind || sp_sum[k].s.w != s[i].w || sp_sum[k].s.h != s[i].h || sp_sum[k].s.id != id)) k++;
        if (k == 256) k = 255;
        else if (k == sp_n) sp_n++, sp_sum[k].s = s[i], sp_sum[k].s.id = id, sp_sum[k].s.ns = 0, sp_sum[k].n = 0;
        sp_sum[k].s.ns += s[i].ns, sp_sum[k].n++;
    }
}
static int by_span(const void *a, const void *b) { const PdirectNvn2Span *x = a, *y = b; return (x->ns < y->ns) - (x->ns > y->ns); } // the span comes first in sp_sum
static void spans_frame(uint64_t frame) {                                // after the present of `frame`, with al
    const int every = spans_every();
    if (every <= 0 || (frame % (uint64_t)every > 1 && every > 1)) return;
    check(pdirect_nvn2_finish(nvn2), "finish for the pass times");
    if (sp_on && ++sp_frames == 20) {
        char b[2400];
        int at = 0;
        uint64_t all = 0, cs = 0;
        for (int i = 0; i < sp_n; i++) all += sp_sum[i].s.ns, cs += sp_sum[i].s.kind == PDIRECT_NVN2_SPAN_COMPUTE ? sp_sum[i].s.ns : 0;
        qsort(sp_sum, (size_t)sp_n, sizeof *sp_sum, by_span);
        for (int i = 0; i < sp_n && i < 40 && at < (int)sizeof b - 90; i++) {
            const PdirectNvn2Span *s = &sp_sum[i].s;
            const double ms = (double)s->ns / 1e6 / sp_frames, n = (double)sp_sum[i].n / sp_frames;
            if (s->kind == PDIRECT_NVN2_SPAN_PASS) at += snprintf(b + at, sizeof b - (size_t)at, "; %ux%u %.2f (%.1f passes)", s->w, s->h, ms, n);
            else if (s->kind == PDIRECT_NVN2_SPAN_COMPUTE) at += snprintf(b + at, sizeof b - (size_t)at, "; compute %llx %.2f (%.1f)", (unsigned long long)s->id, ms, n);
            else if (s->kind == PDIRECT_NVN2_SPAN_CLEAR) at += snprintf(b + at, sizeof b - (size_t)at, "; clear %llu %ux%u %.2f (%.1f)", (unsigned long long)s->id, s->w, s->h, ms, n);
            else at += snprintf(b + at, sizeof b - (size_t)at, "; outside %.2f", ms);
        }
        rt_log("pdirect: GPU ms per frame by pass size and compute program at frame %llu (all %.2f; compute %.2f)%s", (unsigned long long)frame, (double)all / 1e6 / sp_frames, (double)cs / 1e6 / sp_frames, b);
        sp_n = sp_frames = 0;
    }
    sp_on = every == 1 || frame % (uint64_t)every == 0;                  // the next frame counts
}
static int front_waits, catch_up;                                                      // MKW_PDIRECT_OFF 32: the game waits for that
static uint64_t shift_sum, shift_n, late_sum;                              // of the time reports
static void frame_log(void) {
    static PdirectNvn2Stats was;
    static uint64_t flush_was, calls_was, suspend_was, t_was, w_was, f_was, sub_was, work_was, cpu_was;
    PdirectNvn2Stats s;
    if (t_was && kern_now_ns() - t_was < 5000000000ull) return;
    pdirect_nvn2_stats(nvn2, &s);
    PdirectMemStats m;
    pdirect_mem_stats(&dev, PDIRECT_HEAP_COUNT_, &m);
    const uint64_t now = kern_now_ns(), d = s.draws - was.draws, k = frames - f_was;
    const double each = 1e-6 / (double)(k ? k : 1);
    if (t_was) {
        rt_log("pdirect: frame %llu: %.2f ms a frame, %.0f draws, record %.2f ms (%.3f us a draw), resolve %.2f, watch %.2f, waits %.2f, submit %.2f in %.1f, tables %.1f MiB, GPU %.2f (with its waiting %.2f), worker busy %.2f ms, CPU time of submissions %.2f ms; %llu pipelines; skipped %llu/%llu/%llu, missing %u", (unsigned long long)frames,
               (double)(now - t_was) * each, (double)d * each * 1e6, (double)(s.record_ns - was.record_ns) * each, d ? (double)(s.record_ns - was.record_ns) / 1e3 / (double)d : 0,
               (double)(s.resolve_ns - was.resolve_ns) * each, (double)(watch_ns - w_was) * each, (double)(s.wait_ns - was.wait_ns) * each, (double)(dev.stats.submit_ns + dev.stats.flush_ns - sub_was) * each, (double)(s.parts - was.parts) * each * 1e6, (double)(s.table_bytes - was.table_bytes) * each * 1e6 / 1048576, (double)(s.gpu_ns - was.gpu_ns) * each, (double)(s.gpu_span_ns - was.gpu_span_ns) * each, (double)(worked_ns - work_was) * each, (double)(submit_cpu_ns - cpu_was) * each, (unsigned long long)s.pipelines,
               (unsigned long long)s.skipped_draws, (unsigned long long)s.skipped_dispatches, (unsigned long long)s.skipped_ops, missing);
        rt_log("pdirect: ours %llu MiB (%llu mapped): images %llu, %llu MiB, sparse pages %llu MiB; pools %llu + %llu MiB; since the last line %llu uploads, %llu MiB, %llu M ASTC texels",
               (unsigned long long)(m.live_bytes >> 20), (unsigned long long)(m.mapped_bytes >> 20), (unsigned long long)s.images, (unsigned long long)(s.image_bytes >> 20), (unsigned long long)(s.page_bytes >> 20),
               (unsigned long long)(shared_bytes >> 20), (unsigned long long)(own_bytes >> 20), (unsigned long long)(s.uploads - was.uploads), (unsigned long long)((s.upload_bytes - was.upload_bytes) >> 20),
               (unsigned long long)((s.recoded_texels - was.recoded_texels) / 1000000));
        rt_log("pdirect: uniform copies: %.0f and %.0f KiB a frame; flush %.3f ms, submit %.3f ms, suspend %.3f ms a frame; behind the game by %.2f ms, at most %.1f, %llu of %llu over 12 ms", (double)(s.uniform_copies - was.uniform_copies) * each * 1e6, (double)(s.uniform_bytes - was.uniform_bytes) * each * 1e6 / 1024,
               (double)(dev.stats.flush_ns - flush_was) * each, (double)(dev.stats.submit_ns - calls_was) * each, (double)(dev.stats.suspend_ns - suspend_was) * each, (double)lag_sum / 1e6 / (double)(lag_n ? lag_n : 1), (double)lag_most / 1e6, (unsigned long long)lag_over, (unsigned long long)lag_n);
        lag_sum = lag_n = lag_most = lag_over = 0;
        static uint64_t looks_was, hits_was, pages_was;
        rt_log("pdirect: watch: %d ranges, %.1f looks a frame, %.1f ranges and %.1f pages written; so far %llu looks, %llu without a write (%.1f ms), %.1f ms of %.1f in the kernel layer, %llu faults, %llu hot", nwatch, (double)(watch_looks - looks_was) * each * 1e6, (double)(watch_hits - hits_was) * each * 1e6, (double)(watch_pages - pages_was) * each * 1e6, (unsigned long long)watch_looks, (unsigned long long)watch_calm, (double)watch_calm_ns / 1e6, (double)watch_scan_ns / 1e6, (double)watch_ns / 1e6, (unsigned long long)plat_mem_write_watch_faults(0), (unsigned long long)plat_mem_write_watch_hot_skips(0));
        { PdirectNvn2Stats h; pdirect_nvn2_stats(nvn2, &h);
          rt_log("pdirect: so far %llu textures read again, %llu of them only where written, %llu MiB in %.1f ms", (unsigned long long)h.hashes, (unsigned long long)h.part_checks, (unsigned long long)(h.hash_bytes >> 20), (double)h.hash_ns / 1e6); }
        if (watch_idle > 0) rt_log("pdirect: watch: %llu ranges, %llu MiB, let go so far, in %.1f ms", (unsigned long long)let_go, (unsigned long long)(let_go_bytes >> 20), (double)let_go_ns / 1e6);
        if (prot_watch_opened()) rt_log("pdirect: watch: %llu pages opened with the rest of their block so far", (unsigned long long)prot_watch_opened());
        looks_was = watch_looks, hits_was = watch_hits, pages_was = watch_pages;
    }
    // For the comparison with vk_backend.c, which counts every draw that the game asks for, those switched off included.
    const uint64_t seen = (s.draws - was.draws) + (s.condition_draws - was.condition_draws) + (s.skipped_draws - was.skipped_draws);
    if (t_was) rt_log("gate: frame %llu: %.2f ms a frame, %.0f draws, CPU time of submissions %.2f ms (%.3f us a draw)", (unsigned long long)frames, (double)(now - t_was) * each,
                      (double)seen * each * 1e6, (double)(submit_cpu_ns - cpu_was) * each, (double)(submit_cpu_ns - cpu_was) / 1e3 / (double)(seen ? seen : 1));
    gate_ops_log(frames, k);
    if (shift_n) rt_log("pdirect: time reports: %.2f ms from the submit to the end of its work, noticed %.2f ms later; %llu submissions with reports", (double)shift_sum * RT_TICK_NS / 1e6 / (double)shift_n,
                        (double)late_sum * RT_TICK_NS / 1e6 / (double)shift_n, (unsigned long long)shift_n);
    shift_sum = shift_n = late_sum = 0;
    if (t_was) census();
    flush_was = dev.stats.flush_ns, calls_was = dev.stats.submit_ns; suspend_was = dev.stats.suspend_ns;
    was = s, t_was = now, w_was = watch_ns, f_was = frames, work_was = worked_ns, cpu_was = submit_cpu_ns, sub_was = dev.stats.submit_ns + dev.stats.flush_ns;
}
static void held_wait(Held *h) {                                        // as vk_backend.c: MKW_QUEUE_HOLD_MS, then as it stands
    static int ms = -1;
    if (ms < 0) ms = cfg_get("MKW_QUEUE_HOLD_MS") ? atoi(cfg_get("MKW_QUEUE_HOLD_MS")) : 3;
    const uint64_t t0 = kern_now_ns(), limit = (uint64_t)ms * 1000000u;
    plat_mutex_lock(&ql);
    while (!h->ready) {
        const uint64_t d = kern_now_ns() - t0;
        if (d < limit) { q_wait_ns(limit - d); continue; }
        plat_mutex_unlock(&ql);
        gfx_held_force();
        plat_mutex_lock(&ql);
    }
    plat_mutex_unlock(&ql);
}
// ---- time reports ----
// The front end writes the time of the submit into each (nvn_api_cmd.c). When the submission has ended they move, as in vk_exec_xfer.c
// (MKW_REPORT_GPU_END), by the time from its last one to that end: the game picks its resolution and present interval from them.
typedef struct { uint64_t addr, ts; uint64_t value; } TimeReport;
enum { REPORTS = 1024 };
static TimeReport reports[REPORTS];                                      // a ring, under ql but for what the worker is adding
static uint32_t report_in, report_new, report_out;                       // new: with those of the submission that is being recorded
static int time_report(void *ctx, uint64_t addr) {
    (void)ctx;
    if (nvn_gpu_only(addr) || !nvn_report_at_submit()) return nvn_gpu_only(addr);
    if (report_new - __atomic_load_n(&report_out, __ATOMIC_ACQUIRE) < REPORTS)
        reports[report_new++ % REPORTS] = (TimeReport){addr, __atomic_load_n((const uint64_t *)(uintptr_t)(addr + 8), __ATOMIC_RELAXED), 0};
    return 1;
}
// The GPU's clock runs at 100 MHz; by the console's own, one of its ticks takes 10.023 ns. The offset is the smallest seen of late:
// a fence is noticed a little after its time, sometimes hardly.
static uint64_t ended_at(uint32_t fence, uint64_t now) {
    static uint64_t least[2] = {~0ull, ~0ull}, since;
    const uint64_t t = pdirect_nvn2_ended(nvn2, (PdirectFence){fence});
    if (!t) return now;
    const uint64_t at = t * 10 + t / 1000 * 23, off = now - at;          // wraps as it likes
    if (now - since > 250000000u) least[1] = least[0], least[0] = off, since = now;
    else if ((int64_t)(off - least[0]) < 0) least[0] = off;
    const uint64_t best = (int64_t)(least[1] - least[0]) < 0 && least[1] != ~0ull ? least[1] : least[0], end = at + best;
    return (int64_t)(end - now) > 0 || now - end > 200000000u ? now : end;
}
// Under ql, for each submission in order. What it gives is written without the lock: a touch of the game's memory may fault and wait.
typedef struct { TimeReport r[64]; uint32_t n; } Moves;
static void reports_move(const Moves *m) {
    for (uint32_t i = 0; i < m->n; i++) {
        uint64_t *ts = (uint64_t *)(uintptr_t)(m->r[i].addr + 8), was = m->r[i].ts;
        __atomic_compare_exchange_n(ts, &was, m->r[i].value, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);   // not over a later submit's
    }
}
static void reports_ended(uint64_t value, uint32_t fence, Moves *m) {
    if (report_out == report_in || reports[report_out % REPORTS].value > value) { ended_at(fence, kern_now_ns()); return; }
    const uint64_t now = kern_now_ns(), late = (now - ended_at(fence, now)) / RT_TICK_NS, end = rt_ticks() - late;
    uint64_t last = 0;
    uint32_t to = report_out;
    for (; to != report_in && reports[to % REPORTS].value <= value; to++) last = reports[to % REPORTS].ts > last ? reports[to % REPORTS].ts : last;
    for (uint32_t i = report_out; i != to && end > last && m->n < 64; i++)
        if (reports[i % REPORTS].ts) m->r[m->n++] = (TimeReport){reports[i % REPORTS].addr, reports[i % REPORTS].ts, reports[i % REPORTS].ts + (end - last)};
    shift_sum += end > last ? end - last : 0, shift_n++, late_sum += late;
    __atomic_store_n(&report_out, to, __ATOMIC_RELEASE);
}

// What the game says it has written. Its threads must not wait for `al`: the worker holds it while it records a submission, up to 20 ms, and
// they hold a core and locks of the game meanwhile. The worker takes the list before it records what was submitted after.
typedef struct { uint64_t at, end; } Wrote;
static Wrote *wrote, *wrote_taken;                // under wrote_lock; the second is the worker's, under al
static uint32_t wrote_n, wrote_cap, wrote_taken_cap;
static PlatMutex wrote_lock = PLAT_MUTEX_INIT;
static void wrote_apply(void) {                                          // al held
    if (!__atomic_load_n(&wrote_n, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&wrote_lock);
    void *list = wrote; const uint32_t n = wrote_n, cap = wrote_cap;
    wrote = wrote_taken, wrote_cap = wrote_taken_cap, wrote_taken = list, wrote_taken_cap = cap;
    __atomic_store_n(&wrote_n, 0, __ATOMIC_RELEASE);
    plat_mutex_unlock(&wrote_lock);
    for (uint32_t i = 0; i < n; i++) pdirect_nvn2_guest_written(nvn2, wrote_taken[i].at, wrote_taken[i].end - wrote_taken[i].at);
}
static uint64_t passes_at(void);
static void pass_done(void *ctx, uint32_t submission, const PdirectNvn2OpSetRt *rt, uint32_t draws);
static void save_file(const char *kind, uint64_t at, int n, const void *head, size_t headed, const void *m, uint64_t bytes);
static uint64_t save_at[512], save_bytes[512];
static int save_n;
static PdirectNvn2Tex *walk_tex;                                         // by index
static struct { uint64_t ubo[8][32][2], ssbo[8][32][2], tex[8][64]; const PdirectNvn2Prog *prog; int small; } wk;                  // small: a target of a quarter of the screen, as four players have
static FILE *walk_out;
static void walk_want(uint64_t at, uint64_t bytes) {
    if (!at) return;
    for (int i = 0; i < save_n; i++) if (save_at[i] == at) { if (save_bytes[i] < bytes) save_bytes[i] = bytes; return; }
    if (save_n == 512) return;
    save_at[save_n] = at, save_bytes[save_n++] = bytes;
    if (bytes && !nvn_gpu_only(at)) save_file("b", at, 0, NULL, 0, (const void *)(uintptr_t)at, bytes);
}
static void walk_draw(const char *what) {
    int is = 0;
    for (uint32_t i = 0; wk.prog && i < wk.prog->nstage && i < 6; i++)
        for (int k = 0; k < walk_codes; k++) is |= (const void *)(uintptr_t)wk.prog->sd[i].control == walk_code[k];
    if (!wk.small || (!is && !(walk_frame && frames == walk_frame))) return;
    if (!walk_first) walk_first = frames, rt_log("pdirect: the shader of MKW_PDIRECT_WALK is drawn from frame %llu on", (unsigned long long)frames);
    if (!walk_frame && frames >= walk_first + 60) walk_frame = frames, rt_log("pdirect: frame %llu is written down", (unsigned long long)walk_frame);
    if (frames != walk_frame) return;
    if (!walk_out && !(walk_out = fopen("/data/pagc/live/walk.txt", "w"))) { rt_log("pdirect: cannot write walk.txt"); return; }
    fprintf(walk_out, "%s prog %p", what, (const void *)wk.prog);
    for (uint32_t i = 0; i < wk.prog->nstage && i < 6; i++)
        for (int k = 0; k < walk_keys; k++)
            if (walk_key[k].control == (const void *)(uintptr_t)wk.prog->sd[i].control) { const uint8_t *q = walk_key[k].key; fprintf(walk_out, " k%u:%02x%02x%02x%02x", i, q[0], q[1], q[2], q[3]); break; }
    for (int s = 0; s < 2; s++) {
        for (int i = 0; i < 32; i++) if (wk.ssbo[s][i][0]) fprintf(walk_out, " S%d.%d=%llx+%llx", s, i, (unsigned long long)wk.ssbo[s][i][0], (unsigned long long)wk.ssbo[s][i][1]);
        for (int i = 0; i < 32; i++) if (wk.ubo[s][i][0]) fprintf(walk_out, " U%d.%d=%llx+%llx", s, i, (unsigned long long)wk.ubo[s][i][0], (unsigned long long)wk.ubo[s][i][1]);
        for (int i = 0; i < 64; i++) {
            const PdirectNvn2Tex *x = wk.tex[s][i] ? &walk_tex[wk.tex[s][i] & 0xfffff] : NULL;
            if (x) fprintf(walk_out, " T%d.%d=%llx/%x/%dx%dx%d", s, i, (unsigned long long)x->mem, x->d.format, x->d.width, x->d.height, x->d.depth), walk_want(x->mem, 0);
        }
        for (int i = 0; i < 32; i++) walk_want(wk.ssbo[s][i][0], wk.ssbo[s][i][1] < 1u << 20 ? wk.ssbo[s][i][1] : 1u << 20), walk_want(wk.ubo[s][i][0], wk.ubo[s][i][1]);
    }
    fprintf(walk_out, "\n"), fflush(walk_out);
}
static void walk_log(const void *log, int depth) {
    for (const PdirectNvn2OpHdr *h = log; h && h->op != PDIRECT_NVN2_OP_END && h->size >= 8;) {
        const void *b = h + 1;
        const PdirectNvn2OpBindBuf *u = b;
        const PdirectNvn2OpBindHandles *x = b;
        uint64_t target;
        switch (h->op) {
        case PDIRECT_NVN2_OP_JUMP: memcpy(&target, b, 8), h = (const PdirectNvn2OpHdr *)(uintptr_t)target; continue;
        case PDIRECT_NVN2_OP_CALL: memcpy(&target, b, 8); if (depth < 8) walk_log((const void *)(uintptr_t)target, depth + 1); break;
        case PDIRECT_NVN2_OP_BIND_PROGRAM: wk.prog = ((const PdirectNvn2OpBindProgram *)b)->prog; break;
        case PDIRECT_NVN2_OP_BIND_UBO: if ((unsigned)u->stage < 8 && (unsigned)u->index < 32) wk.ubo[u->stage][u->index][0] = u->addr, wk.ubo[u->stage][u->index][1] = u->size; break;
        case PDIRECT_NVN2_OP_BIND_SSBO: if ((unsigned)u->stage < 8 && (unsigned)u->index < 32) wk.ssbo[u->stage][u->index][0] = u->addr, wk.ssbo[u->stage][u->index][1] = u->size; break;
        case PDIRECT_NVN2_OP_BIND_TEX: for (int i = 0; i < x->n && i < 32; i++) if ((unsigned)x->stage < 8 && (unsigned)(x->first + i) < 64) memcpy(&wk.tex[x->stage][x->first + i], (const uint8_t *)x->h + 8 * i, 8); break;
        case PDIRECT_NVN2_OP_SET_RT: {
            const PdirectNvn2OpSetRt *q = b;
            const PdirectNvn2Tex *c = q->n > 0 ? q->color[0] : NULL;
            wk.small = frames >= 1000 && c && c->d.width == 1280 && c->d.height == 720 && c->d.format == 0x3f;
            break;
        }
        case PDIRECT_NVN2_OP_DRAW: walk_draw("DRAW"); break;
        case PDIRECT_NVN2_OP_DRAW_IDX: walk_draw("DRAW_IDX"); break;
        case PDIRECT_NVN2_OP_DRAW_IDX_IND: walk_draw("DRAW_IDX_IND"); break;
        }
        h = (const PdirectNvn2OpHdr *)((const uint8_t *)h + ((h->size + 7u) & ~7u));
    }
}
static int memory_low;                                                   // the game found no memory: bit 0 for the thread that looks after it, bit 1 for the worker
void nvn_pin_sweep_point(void);                                          // nvn_api_cmd.c
static void run_submit(Item *it) {
    const void *log[256];
    PdirectFence f = {0};
    int n = 0;
    const int held = it->held != NULL;
    if (it->held) {
        held_wait(it->held);
        it->h = it->held->h, it->n = it->held->n;
        if (it->held->submit_no > it->submit_no) it->submit_no = it->held->submit_no;
        free(it->held);
    }
    plat_mutex_lock(&al);
    wrote_apply();
    static int minus_w = -1;
    if (minus_w < 0) minus_w = opened_minus_w;
    if (minus_w != (nvn_depth_minus_w() != 0)) rt_fatal("pdirect: the depth mode changed after the back end was opened");
    if (gate_ops_on()) for (int i = 0; i < it->n; i++) gate_ops_walk(nvn_op_first(it->h[i]), 0);
    watch_look(held ? 0 : it->put_at);
    if (walk_tex) for (int i = 0; i < it->n; i++) walk_log(nvn_op_first(it->h[i]), 0);
    static int passing;
    const int pass = walk_frame && passes_at() && frames <= walk_frame + 1;
    if (walk_tex && pass != passing) passing = pass, pdirect_nvn2_set_passed(nvn2, pass ? pass_done : NULL);
    for (int i = 0; i < it->n; i++) {
        log[n++] = nvn_op_first(it->h[i]);
        if (n == 256 || i + 1 == it->n) check(pdirect_nvn2_submit(nvn2, log, (uint32_t)n, &f), "submit"), n = 0;
    }
    pdirect_mem_poll(&dev);
    if (!f.value) f.value = dev.submitted;
    plat_mutex_unlock(&al);
    free(it->h);
    if (__atomic_load_n(&memory_low, __ATOMIC_ACQUIRE) & 2) {
        __atomic_fetch_and(&memory_low, ~2, __ATOMIC_ACQ_REL);
        plat_mutex_lock(&al), pdirect_nvn2_low_memory(nvn2), plat_mutex_unlock(&al);
    }
    nvn_pin_sweep_point();                                               // the front end's texture copies: nobody else lets go of old ones. The adapter keeps none
    plat_mutex_lock(&ql);
    for (uint32_t i = report_in; i != report_new; i++) reports[i % REPORTS].value = it->value;
    report_in = report_new;
    fence_of[it->value % FENCES] = f.value, issued = it->value, submit_done = it->submit_no;
    const uint64_t late = kern_now_ns() - it->put_at;
    lag_sum += late, lag_n++, lag_most = late > lag_most ? late : lag_most, lag_over += late > 12000000;
    q_tell();
    plat_mutex_unlock(&ql);
}
// What held the worker up for longer than 12 ms, and what the adapter did meanwhile.
static void slow_note(const Item *it, const PdirectNvn2Stats *a, uint64_t kernel_was, uint64_t sent_was, uint64_t cpu, uint64_t ns) {
    static int notes;
    static uint64_t from;                                                // MKW_PDIRECT_SLOW: milliseconds from which a submission is worth a line
    if (!from) from = (uint64_t)(cfg_get("MKW_PDIRECT_SLOW") ? atoi(cfg_get("MKW_PDIRECT_SLOW")) : 12) * 1000000 + 1;
    if (ns < from || (it->kind == K_PRESENT && ns < 30000000) || notes >= 3000) return;
    PdirectNvn2Stats b;
    PdirectMemStats m;
    static uint64_t maps, kw, kb, rw, rb;
    pdirect_nvn2_stats(nvn2, &b), pdirect_mem_stats(&dev, PDIRECT_HEAP_COUNT_, &m), notes++;
    rt_log("pdirect: slow at frame %llu: %s %.1f ms, on the CPU %.1f, sending %.1f: record %.1f, resolve %.1f, waits %.1f; %llu draws, %llu shaders, %llu pipelines, %llu uploads (%llu KiB), %lld images, %lld pages, %llu kernel maps; guest %.1f, images %.1f, pages %.1f, keeping %.1f, kernel %.1f ms", (unsigned long long)frames,
           it->kind == K_SUBMIT ? "submission" : it->kind == K_PRESENT ? "present" : "registration", (double)ns / 1e6, (double)cpu / 1e6, (double)(dev.stats.submit_ns + dev.stats.flush_ns - sent_was) / 1e6, (double)(b.record_ns - a->record_ns) / 1e6, (double)(b.resolve_ns - a->resolve_ns) / 1e6,
           (double)(b.wait_ns - a->wait_ns) / 1e6, (unsigned long long)(b.draws - a->draws), (unsigned long long)(b.shaders - a->shaders), (unsigned long long)(b.pipelines - a->pipelines), (unsigned long long)(b.uploads - a->uploads),
           (unsigned long long)((b.upload_bytes - a->upload_bytes) >> 10), (long long)(b.images - a->images), (long long)((b.page_bytes >> 16) - (a->page_bytes >> 16)), (unsigned long long)(m.kernel_map_calls - maps), (double)(b.guest_ns - a->guest_ns) / 1e6, (double)(b.image_ns - a->image_ns) / 1e6, (double)(b.page_ns - a->page_ns) / 1e6,
           (double)(b.keep_ns - a->keep_ns) / 1e6, (double)(dev.stats.kernel_ns - kernel_was) / 1e6);
    if (b.resolve_ns - a->resolve_ns > 5000000)
        rt_log("pdirect: of that: hash %.1f, opaque %.1f, upload %.1f, untile %.1f, shaders %.1f ms", (double)(b.hash_ns - a->hash_ns) / 1e6, (double)(b.opaque_ns - a->opaque_ns) / 1e6, (double)(b.upload_ns - a->upload_ns) / 1e6,
               (double)(b.untile_ns - a->untile_ns) / 1e6, (double)(b.shader_ns - a->shader_ns) / 1e6);
    if (b.shaders != a->shaders || b.hashes != a->hashes)
        rt_log("pdirect: since the last such line: shader names %.1f ms for %llu KiB, reading them %.1f ms for %llu KiB; in this one %llu hashes of %llu KiB, %llu found the same", (double)(key_ns - kw) / 1e6, (unsigned long long)(key_bytes - kb) >> 10,
               (double)(read_ns - rw) / 1e6, (unsigned long long)(read_bytes - rb) >> 10, (unsigned long long)(b.hashes - a->hashes), (unsigned long long)(b.hash_bytes - a->hash_bytes) >> 10, (unsigned long long)(b.same_uploads - a->same_uploads));
    kw = key_ns, kb = key_bytes, rw = read_ns, rb = read_bytes;
    maps = m.kernel_map_calls;
}
// MKW_PDIRECT_BURST=frame:count[,frame:count...] (diagnosis): that many pictures in a row as they are on the screen, copied by the GPU
// behind each flip, so that nothing waits and the timing stays the game's. Written at half size afterwards, by a thread of its own, to
// MKW_SHOTS_DIR as b<frame>.png. One burst at a time: one that begins while the last is being written is left out and logged.
void rt_write_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h);
enum { BURST_MAX = 16 };
static struct { PdirectMem mem; uint64_t first, bytes; uint32_t count, taken; PdirectFence last; int state; } burst; // state: 0 free, 1 taking, 2 writing, 3 written
static void burst_write(void *arg) {
    (void)arg;
    const PdirectSurface *s = &dev.display_surface;
    const uint32_t w = s->desc.width / 2, h = s->desc.height / 2;
    const char *dir = cfg_get("MKW_SHOTS_DIR") ? cfg_get("MKW_SHOTS_DIR") : ".";
    uint8_t *out = malloc(4ull * w * h);
    plat_file_mkdir_p(dir);
    while ((int32_t)(pdirect_fence_seen(&dev) - burst.last.value) < 0) plat_wait_ns(1000000);
    for (uint32_t i = 0; out && i < burst.taken; i++) {
        const uint8_t *px = burst.mem.cpu + i * burst.bytes;
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                uint32_t sum[3] = {2, 2, 2};
                for (uint32_t k = 0; k < 4; k++) {
                    const uint8_t *q = px + pdirect_surface_offset(s, 0, 0, 2 * x + (k & 1), 2 * y + (k >> 1), 0, 0);
                    sum[0] += q[2], sum[1] += q[1], sum[2] += q[0];
                }
                uint8_t *o = out + 4ull * (y * w + x);
                o[0] = (uint8_t)(sum[0] >> 2), o[1] = (uint8_t)(sum[1] >> 2), o[2] = (uint8_t)(sum[2] >> 2), o[3] = 255;
            }
        char path[PLAT_PATH_MAX];
        snprintf(path, sizeof path, "%s/b%05llu.png", dir, (unsigned long long)(burst.first + i));
        rt_write_png(path, out, w, h);
    }
    rt_log("pdirect: burst at frame %llu: %u pictures written", (unsigned long long)burst.first, burst.taken);
    free(out);
    __atomic_store_n(&burst.state, 3, __ATOMIC_RELEASE);
}
// MKW_PDIRECT_DUMP=frame (diagnosis): of each small image in use after that frame, what it holds, layer by layer.
static const PdirectNvn2Tex *dump_tex[1024];
static int dump_n;
static void dump_add(void *ctx, const PdirectNvn2Tex *t, uint64_t bytes, uint32_t format, uint32_t idle, int released) {
    (void)ctx, (void)bytes, (void)format;
    if (!released && idle < 40 && t->d.width <= 256 && t->d.format < 0x50 && dump_n < 1024) dump_tex[dump_n++] = t;
}
static void dump_images(uint64_t frame) {                                // the worker, al held
    static uint64_t at = UINT64_MAX;
    if (at == UINT64_MAX) at = cfg_get("MKW_PDIRECT_DUMP") ? strtoull(cfg_get("MKW_PDIRECT_DUMP"), NULL, 10) : 0;
    if (!at || frame != at) return;
    dump_n = 0, pdirect_nvn2_list_images(nvn2, dump_add, NULL);
    for (int i = 0; i < dump_n; i++) {
        const PdirectNvn2Tex *t = dump_tex[i];
        for (uint32_t layer = 0; layer < 8; layer++) {
            uint32_t format, w, h;
            const uint64_t bytes = pdirect_nvn2_read_image(nvn2, t, 0, layer, NULL, 0, &format, &w, &h);
            uint8_t *m = bytes ? malloc(bytes) : NULL;
            if (!m) break;
            if (!pdirect_nvn2_read_image(nvn2, t, 0, layer, m, bytes, &format, &w, &h)) { free(m); break; }
            uint64_t set = 0, nan = 0;
            for (uint64_t k = 0; k < bytes; k++) set += m[k] != 0;
            for (uint64_t k = 0; k + 1 < bytes; k += 2) nan += (m[k + 1] & 0x7c) == 0x7c;
            char first[40]; int o = 0;
            for (uint64_t k = 0; k < bytes && k < 16; k++) o += snprintf(first + o, sizeof first - (size_t)o, "%02x", m[k]);
            rt_log("dump: %#llx fmt %x %dx%dx%d levels %d flags %x layer %u: %llu bytes, %.0f%% set, %llu like NaN16, %s", (unsigned long long)t->mem, t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.flags, layer,
                   (unsigned long long)bytes, 100.0 * (double)set / (double)bytes, (unsigned long long)nan, first);
            free(m);
        }
    }
}
// MKW_PDIRECT_PASSES=frame (diagnosis): every target after every pass of the frame after that one, into /data/pagc/live as the replay saves them.
static uint64_t passes_at(void) {
    static uint64_t at = UINT64_MAX;
    if (at == UINT64_MAX) at = cfg_get("MKW_PDIRECT_PASSES") ? strtoull(cfg_get("MKW_PDIRECT_PASSES"), NULL, 10) : 0;
    return at == 1 && walk_frame ? walk_frame : at;                      // 1: the frame MKW_PDIRECT_WALK finds
}
static void pass_done(void *ctx, uint32_t submission, const PdirectNvn2OpSetRt *rt, uint32_t draws) {
    static uint32_t n;
    (void)ctx;
    if (passes_at() < 2 || frames < passes_at() || frames > passes_at() + (walk_frame != 0)) return;
    for (int i = 0; i < 9; i++) {
        const PdirectNvn2Tex *t = i < 8 ? rt->color[i] : rt->depth;
        if (!t) continue;
        const int has = i < 8 ? rt->has_cview[i] : rt->has_dview;
        const PdirectNvn2View *v = i < 8 ? &rt->cview[i] : &rt->dview;
        const uint32_t level = has && v->set_levels ? (uint32_t)v->base_level : 0, layer = has && v->set_layers ? (uint32_t)v->min_layer : 0;
        uint32_t head[4] = {0};
        const uint64_t bytes = pdirect_nvn2_read_image(nvn2, t, level, layer, NULL, 0, &head[0], &head[1], &head[2]);
        rt_log("pass %u target %d: %ux%u format %u level %u layer %u memory %#llx, submission %u, %u draws", n, i, bytes ? head[1] : 0, bytes ? head[2] : 0, bytes ? head[0] : 0, level, layer, (unsigned long long)t->mem, submission, draws);
        void *m = bytes && head[1] <= 2560 && (head[1] >= 320 || !i) ? malloc(bytes) : NULL;
        if (m && pdirect_nvn2_read_image(nvn2, t, level, layer, m, bytes, &head[0], &head[1], &head[2])) {
            char name[64];
            snprintf(name, sizeof name, "/data/pagc/live/q%03ut%d.raw", n, i);
            FILE *o = fopen(name, "wb");
            if (o) fwrite(head, 1, sizeof head, o), fwrite(m, 1, bytes, o), fclose(o);
            else rt_log("pdirect: cannot write %s", name);
        }
        free(m);
    }
    n++;
}
// MKW_PDIRECT_SAVE=frame,ADDR+BYTES[,ADDR+BYTES...] (diagnosis, hexadecimal): that memory of the game after the frame, and the first level and layer
// of each image that starts at one of the addresses, into /data/pagc/live.
static void save_file(const char *kind, uint64_t at, int n, const void *head, size_t headed, const void *m, uint64_t bytes) {
    char name[80];
    snprintf(name, sizeof name, "/data/pagc/live/%s%llx.%d", kind, (unsigned long long)at, n);
    FILE *o = fopen(name, "wb");
    if (!o) { rt_log("pdirect: cannot write %s", name); return; }
    if (headed) fwrite(head, 1, headed, o);
    fwrite(m, 1, bytes, o), fclose(o);
}
static uint64_t save_at[512], save_bytes[512];
static int save_n;
static void save_add(void *ctx, const PdirectNvn2Tex *t, uint64_t bytes, uint32_t format, uint32_t idle, int released) {
    (void)ctx, (void)bytes, (void)format, (void)idle, (void)released;
    for (int i = 0; i < save_n; i++) if (t->mem == save_at[i] && dump_n < 1024) dump_tex[dump_n++] = t;
}
static void save_inputs(uint64_t frame) {                                // the worker, al held
    static const char *e; static uint64_t at = UINT64_MAX;
    if (at == UINT64_MAX) { e = cfg_get("MKW_PDIRECT_SAVE"); at = e ? strtoull(e, (char **)&e, 10) : 0; }
    const int walked = walk_frame && frame == walk_frame + 1;            // frames counts up before this is asked
    if (!walked && (!at || frame != at)) return;
    check(pdirect_nvn2_finish(nvn2), "finish");
    while (!walked && *e == ',' && save_n < 512) {
        const uint64_t a = strtoull(e + 1, (char **)&e, 16), n = *e == '+' ? strtoull(e + 1, (char **)&e, 16) : 0;
        save_at[save_n] = a, save_bytes[save_n++] = n;
    }
    for (int i = 0; i < save_n; i++)
        if (save_bytes[i] && !nvn_gpu_only(save_at[i])) save_file("m", save_at[i], 0, NULL, 0, (const void *)(uintptr_t)save_at[i], save_bytes[i]);
    dump_n = 0, pdirect_nvn2_list_images(nvn2, save_add, NULL);
    for (int i = 0; i < dump_n; i++) {
        const PdirectNvn2Tex *t = dump_tex[i];
        uint32_t head[4] = {0};
        const uint64_t bytes = pdirect_nvn2_read_image(nvn2, t, 0, 0, NULL, 0, &head[0], &head[1], &head[2]);
        void *m = bytes && bytes <= 64u << 20 ? malloc(bytes) : NULL;
        rt_log("save: %#llx game's format %x %dx%dx%d: held as %u, %ux%u, %llu bytes", (unsigned long long)t->mem, t->d.format, t->d.width, t->d.height, t->d.depth, head[0], head[1], head[2], (unsigned long long)bytes);
        if (m && pdirect_nvn2_read_image(nvn2, t, 0, 0, m, bytes, &head[0], &head[1], &head[2])) save_file("i", t->mem, i, head, sizeof head, m, bytes);
        free(m);
    }
}
// The sheet of button icons is redrawn for the controller in use (ui/glyphs), as the Vulkan back end does when it uploads it. Here that is done
// after the fact, in the image: a sheet is looked at once it has been used, and again when the icons change.
typedef struct { PdirectNvn2Tex t; uint64_t next; int tries; } Sheet;
static Sheet sheets[16];
static int sheets_n;
static uint8_t *sheet_was;                                               // the sheet as the game has it
static PdirectNvn2Tex sheet_tex;
static uint32_t sheet_gen;
enum { SHEET_W = 1024, SHEET_BYTES = SHEET_W * SHEET_W * 4 };
static void sheet_seen(const PdirectNvn2Tex *t) {                        // a texture is registered
    if (t->d.width != SHEET_W || t->d.height != SHEET_W || (t->d.format != 0x25 && t->d.format != 0x38) || t->d.depth > 1 || nvn_gpu_only(t->mem)) return;
    for (int i = 0; i < sheets_n; i++) if (sheets[i].t.mem == t->mem) { sheets[i] = (Sheet){.t = *t}; return; }
    if (sheets_n < 16) sheets[sheets_n++] = (Sheet){.t = *t};
}
static void sheet_draw(uint8_t *m) {
    const PdirectNvn2CopyRegion all = {.width = SHEET_W, .height = SHEET_W, .depth = 1};
    sheet_gen = glyphs_generation();
    if (glyphs_apply(sheet_tex.mem, sheet_tex.d.format, SHEET_W, SHEET_W, m, SHEET_W * 4))
        check(pdirect_nvn2_write_texels(nvn2, &sheet_tex, NULL, &all, m, SHEET_W * 4, SHEET_BYTES), "button icons");
}
static void sheet_look(uint64_t frame) {                                 // the worker after a present, al held
    for (int i = 0; i < sheets_n; i++) {
        Sheet *s = &sheets[i];
        uint32_t format, w, h;
        if (frame < s->next || pdirect_nvn2_read_image(nvn2, &s->t, 0, 0, NULL, 0, &format, &w, &h) != SHEET_BYTES) continue;
        uint8_t *m = malloc(SHEET_BYTES), *was = malloc(SHEET_BYTES);
        int found = 0;
        if (m && was && pdirect_nvn2_read_image(nvn2, &s->t, 0, 0, m, SHEET_BYTES, &format, &w, &h)) {
            memcpy(was, m, SHEET_BYTES);
            if (glyphs_apply(s->t.mem, s->t.d.format, SHEET_W, SHEET_W, m, SHEET_W * 4)) {
                found = 1, sheet_tex = s->t, free(sheet_was), sheet_was = was, was = NULL;
                memcpy(m, sheet_was, SHEET_BYTES), sheet_draw(m);
                rt_log("pdirect: button icons drawn at frame %llu", (unsigned long long)frame);
            }
        }
        free(m), free(was);
        s->next = frame + 60;
        if (found || ++s->tries >= 4) sheets[i--] = sheets[--sheets_n];
        return;                                                          // one a frame
    }
    if (!sheet_was || frame % 6 || glyphs_generation() == sheet_gen) return;
    uint8_t *m = malloc(SHEET_BYTES);
    if (m) memcpy(m, sheet_was, SHEET_BYTES), sheet_draw(m);
    free(m);
}
static void burst_frame(uint64_t frame) {                                // the worker, after the present of this frame
    static uint64_t at[32], many[32];
    static int n = -1;
    if (n < 0) {
        n = 0;
        for (const char *e = cfg_get("MKW_PDIRECT_BURST"); e && n < 32;) {
            unsigned long long f, c;
            if (sscanf(e, "%llu:%llu", &f, &c) != 2) break;
            at[n] = f, many[n++] = c < BURST_MAX ? c : BURST_MAX;
            e = strchr(e, ','), e = e ? e + 1 : NULL;
        }
    }
    if (!n) return;
    if (__atomic_load_n(&burst.state, __ATOMIC_ACQUIRE) == 3) burst.state = 0;
    for (int i = 0; i < n; i++)
        if (at[i] == frame) {
            if (burst.state) { rt_log("pdirect: the burst at frame %llu is left out: the last one is still being written", (unsigned long long)frame); continue; }
            burst.bytes = (dev.display_surface.bytes + 0xffff) & ~0xffffull;
            if (!burst.mem.size && pdirect_mem_alloc(&dev, PDIRECT_HEAP_MAIN, burst.bytes * BURST_MAX, 65536, &burst.mem)) { rt_log("pdirect: no memory for a burst"), n = 0; return; }
            burst.first = frame, burst.count = (uint32_t)many[i], burst.taken = 0, burst.state = 1;
        }
    if (burst.state != 1) return;
    const PdirectMem *shown = &dev.display[(dev.flips - 1) % PDIRECT_DISPLAY_BUFFERS];
    PdirectFrame f;
    check(pdirect_frame_begin(&dev, &(PdirectChunkPlan){.dwords = 4096, .table_bytes = 4096, .starts_part = 1, .labels = 16}, 1, &f), "a burst");
    pdirect_barrier(&f.chunk[0], PDIRECT_ACCESS_ALL_, PDIRECT_ACCESS_ALL_);
    for (uint64_t o = 0; o < dev.display_surface.bytes; o += 16u << 20) {
        const uint64_t left = dev.display_surface.bytes - o;
        pdirect_copy(&f.chunk[0], burst.mem.gpu + burst.taken * burst.bytes + o, shown->gpu + o, (uint32_t)(left < 16u << 20 ? left : 16u << 20));
    }
    check(pdirect_submit(&f, 0, 0, &burst.last), "a burst");
    if (++burst.taken < burst.count) return;
    burst.state = 2;
    if (!plat_thread_spawn(burst_write, NULL, "pdirect burst", 0)) burst.state = 0;
}
// MKW_PDIRECT_CORE=N (-1: off): the worker alone on processor N, every other thread off it and off its sibling. A title has processors 0 to 12;
// 2k and 2k+1 share a core, and the sibling of 12 is the system's: with 12 nobody of ours shares the worker's core, and the others lose one processor.
static void own_core(void) {
    const int n = cfg_get("MKW_PDIRECT_CORE") ? atoi(cfg_get("MKW_PDIRECT_CORE")) : -1;
    uint64_t all = 0, first = 0;
    plat_cpu_cores(&all, &first);
    if (n < 0 || n > 63 || !(all >> n & 1)) return;
    const uint64_t others = all & ~(3ull << (n & ~1));
    const int moved = plat_process_affinity(others);
    rt_log("pdirect: the worker on processor %d%s, the others on %#llx%s (MKW_PDIRECT_CORE)", n, plat_thread_affinity(NULL, 1ull << n) ? "" : " FAILED", (unsigned long long)others, moved ? "" : " FAILED for some");
}
static void worker(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_ABOVE_NORMAL);
    own_core();
    plat_mutex_lock(&ql);
    for (;;) {
        hang_mark(NULL);
        while (!q_n) q_wait();
        Item it = q[q_head];
        q_head = (q_head + 1) % QUEUE, q_n--, busy = 1;
        q_tell();
        plat_mutex_unlock(&ql);
        hang_mark(it.kind == K_SUBMIT ? "pdirect: a submission" : it.kind == K_PRESENT ? "pdirect: a present" : "pdirect: a registration");
        const uint64_t began = kern_now_ns();
        PdirectNvn2Stats before;
        pdirect_nvn2_stats(nvn2, &before);
        const uint64_t kernel_was = dev.stats.kernel_ns, sent_was = dev.stats.submit_ns + dev.stats.flush_ns, cpu_was = plat_self_cpu_ns();
        if (it.kind == K_PRESENT && it.at) {                            // the front end spaces the frames: not before its time (MKW_PDIRECT_PACE=0: at once)
            static int pace = -1;
            static uint64_t at_was, out_was;                             // the time of the one before, and when it really went out
            if (pace < 0) pace = cfg_get("MKW_PDIRECT_PACE") ? atoi(cfg_get("MKW_PDIRECT_PACE")) : 2;
            const uint64_t now = kern_now_ns();
            // The game's times can lie a frame behind its presents for good. Held until then, a frame that is let go early (below) is followed by one
            // that waits twice as long. So: as far from the one before as the game wants them apart, and never later than the game's time (MKW_PDIRECT_PACE=1: at the game's time).
            const uint64_t apart = it.at - at_was, asked = it.at;
            if (pace > 1 && at_was && it.at > at_was && apart < 100000000u && out_was + apart < it.at) it.at = out_was + apart;
            at_was = asked;
            held_from = held_to = now, held_short = 0;
            if (pace && it.at > now && it.at - now < 100000000u) {
                // The game must not wait for this in its next present: it often holds a lock there, and what loads would stand still.
                // And it ends early when anybody waits for what this thread has still to do.
                plat_mutex_lock(&ql), holding = 1, q_tell();
                for (uint64_t t = now; !hurry && t < it.at; t = kern_now_ns()) q_wait_ns(it.at - t);
                held_short = hurry > 0;
                plat_mutex_unlock(&ql);
                held_to = kern_now_ns();
                __atomic_fetch_add(&tr_ready_ns, held_to - now, __ATOMIC_RELAXED);
            }
            out_was = held_to;
        }
        if (it.kind == K_SUBMIT) run_submit(&it);
        else {
            plat_mutex_lock(&al);
            if (it.kind == K_TEXREG) {
                check(pdirect_nvn2_texture_register(nvn2, (uint32_t)it.id, (const PdirectNvn2Tex *)it.tex, it.has_view ? (const PdirectNvn2View *)&it.view : NULL), "a texture"), walk_tex ? (void)(walk_tex[it.id & 0xfffff] = *(const PdirectNvn2Tex *)it.tex) : (void)0, sheet_seen((const PdirectNvn2Tex *)it.tex), free(it.tex);
            } else if (it.kind == K_SAMPREG) check(pdirect_nvn2_sampler_register(nvn2, (uint32_t)it.id, (const PdirectNvn2SampPar *)&it.samp), "a sampler");
            else if (it.kind == K_MAP) map_virtual(it.map, it.n), free(it.map);
            else if (it.kind == K_RELEASE) pdirect_nvn2_texture_release(nvn2, (const PdirectNvn2Tex *)it.tex), free(it.tex);
            else {
                const PdirectNvn2Tex *shown = (const PdirectNvn2Tex *)it.tex;
                const int *c = it.crop, w = (int)shown->d.width, h = (int)shown->d.height;     // the part of it on the screen, or all of it
                const int part = it.has_crop && c[2] > 0 && c[3] > 0 && c[0] >= 0 && c[1] >= 0 && c[0] + c[2] <= w && c[1] + c[3] <= h;
                const uint32_t r[4] = {part ? (uint32_t)c[0] : 0, part ? (uint32_t)c[1] : 0, (uint32_t)(part ? c[2] : w), (uint32_t)(part ? c[3] : h)};
                check(pdirect_nvn2_present_part(nvn2, shown, r), "present");
                frames++, burst_frame(frames), sheet_look(frames), dump_images(frames), save_inputs(frames);
                const uint64_t frame = __atomic_add_fetch(&gfx_counters.frames, 1, __ATOMIC_RELAXED);
                hang_frame(frame);
                gate_present(frame);
                { PdirectNvn2Stats now_st; pdirect_nvn2_stats(nvn2, &now_st); trace_row(frame, &now_st, submit_cpu_ns, worked_ns, it.put_at); }
                pace_row(frame, &it);
                spans_frame(frame);
                frame_log();
            }
            plat_mutex_unlock(&al);
        }
        const uint64_t cpu = plat_self_cpu_ns() - cpu_was;
        if (it.kind == K_SUBMIT) submit_cpu_ns += cpu;
        slow_note(&it, &before, kernel_was, sent_was, cpu, kern_now_ns() - began);
        worked_ns += kern_now_ns() - began;
        plat_mutex_lock(&ql);
        if (it.kind == K_PRESENT) presents_done++, holding = 0;
        busy = 0;
        q_tell();
    }
}
static uint64_t put(Item *it) {
    start();
    plat_mutex_lock(&ql);
    while (q_n == QUEUE) q_wait();
    if (it->kind == K_SUBMIT) {
        while (queued + 1 >= done + FENCES) {                           // never in a game: 4,096 submissions behind
            plat_mutex_unlock(&ql);
            gfx_pdirect_backend.fence_wait(done + 1, 1000000000u);
            plat_mutex_lock(&ql);
        }
        it->value = ++queued;
    }
    const uint64_t v = it->value;
    it->put_at = kern_now_ns();
    q[(q_head + q_n++) % QUEUE] = *it;
    q_tell();
    if (it->kind == K_SUBMIT && catch_up)                                // not for longer: one that is held becomes ready on this thread
        for (const uint64_t end = kern_now_ns() + 12000000u; issued < v && kern_now_ns() < end;) q_wait_ns(1000000u);
    plat_mutex_unlock(&ql);
    if (it->kind == K_SUBMIT && catch_up > 1)                            // MKW_PDIRECT_OFF 128: until the GPU has ended it
        for (const uint64_t end = kern_now_ns() + 30000000u; gfx_pdirect_backend.fence_done() < v && kern_now_ns() < end;) plat_wait_ns(100000);
    return v;
}
// MKW_PDIRECT_MEMTRACE: the last MEM_EVENTS mappings, allocations and frees go to that file, 40 bytes each, for the address of a GPU page
// fault: memtrace.py. What is unmapped is written at once: the process may not live much longer.
enum { MEM_EVENTS = 1 << 21 };
static FILE *mem_out;
static void mem_event(void *ctx, const PdirectMemEvent *e) {
    static uint64_t number;
    const uint64_t row[5] = {++number, e->gpu, e->size, (uint64_t)(uintptr_t)e->caller, (uint64_t)e->what << 32 | e->fence};
    (void)ctx;
    if (number == 1) fwrite((const uint64_t[5]){0, 0, 0, (uint64_t)(uintptr_t)mem_event, 0}, 40, 1, mem_out);    // where the program lies
    if (number % MEM_EVENTS == 0) fseek(mem_out, 0, SEEK_SET);
    fwrite(row, sizeof row, 1, mem_out);
    if (e->what == PDIRECT_MEM_UNMAPPED) fflush(mem_out);
}
// What the Vulkan back end's memory governor does for the game and for malloc, on a thread of its own here. Without it malloc asks for whole
// 16 MiB areas only (a Knockout Tour of 20 minutes ended with the largest free one at 12 MiB), nobody lists the small free areas
// that the game's own memory should fill first (MKW_DMEM_BESTFIT), and memory that runs out stops the game at once (MKW_OOM_WAIT).
static void out_of_memory(uint64_t need) { (void)need, __atomic_store_n(&memory_low, 3, __ATOMIC_RELEASE); }   // in a fault handler: a flag only
static void heap_thread(void *arg) {
    (void)arg;
    plat_thread_background();
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    const int wait = rt_knob("OOM_WAIT", "1");
    plat_mem_oom_wait_mode(RT_KNOB_ON(wait));
    plat_mem_oom_hook(out_of_memory);
    uint64_t said = 0;
    int behind = 0;                                                      // rounds that the worker has not taken bit 1
    for (;;) {
        rt_heap_care("pdirect", plat_now_ns());
        plat_mem_dmem_watch_tick();
        const uint64_t largest = plat_mem_dmem_avail();
        if (largest < 1536ull << 20) plat_mem_dmem_free_total();         // lists the free areas; 50 to 200 us
        const int low = __atomic_fetch_and(&memory_low, ~1, __ATOMIC_ACQ_REL) & 1;   // bit 0: for this thread, bit 1: for the worker
        if (low || largest < 128ull << 20) plat_mem_guest_slab_trim();
        behind = __atomic_load_n(&memory_low, __ATOMIC_ACQUIRE) & 2 ? behind + 1 : 0;
        if (behind > 1 && nvn2 && plat_mutex_trylock(&al)) {             // it has nothing to do, or waits for memory itself, as may whoever gives it work
            __atomic_fetch_and(&memory_low, ~2, __ATOMIC_ACQ_REL);
            pdirect_nvn2_low_memory(nvn2), behind = 0;
            plat_mutex_unlock(&al);
        }
        uint64_t oom[3];
        plat_mem_oom_stats(oom);
        if (oom[0] != said)
            rt_log("pdirect: the game waited for memory %llu times so far, %.1f ms in all; %llu times in vain (MKW_OOM_WAIT)", (unsigned long long)oom[0], (double)oom[1] / 1e6, (unsigned long long)oom[2]), said = oom[0];
        plat_sleep_ns(low || behind ? 20000000ull : largest < (128ull << 20) ? 200000000ull : 500000000ull);
    }
}
static void start(void) {
    static PlatMutex once = PLAT_MUTEX_INIT;
    if (__atomic_load_n(&started, __ATOMIC_ACQUIRE)) return;
    plat_mutex_lock(&once);
    if (!started) {
        pack_open();
        if (cfg_get("MKW_PDIRECT_WALK")) walk_tex = calloc(1u << 20, sizeof *walk_tex);
        const int off = cfg_get("MKW_PDIRECT_OFF") ? atoi(cfg_get("MKW_PDIRECT_OFF")) : 0;   // diagnosis: 1 BC1, 2 uploads by the GPU, 4 dropping sparse pages, 8 copies of uniform buffers, 16: flush commands from the CPU cache, 32: the game waits until its submission is recorded
        catch_up = (off >> 5 & 1) + 2 * (off >> 7 & 1), front_waits = !(off & 64), count_queued = !(off & 512);                   // 64: the worker waits for the screen
        const PdirectConfig c = {.flags = (off & 16 ? 0 : PDIRECT_NO_CPU_FLUSH) | (off & 256 ? PDIRECT_SUSPEND_INLINE : 0), .frames = 12, .frame_dwords = 1u << 20, .frame_table_bytes = 32u << 20, .ring_dwords = 4u << 20, .ring_table_bytes = 80u << 20, .low_bytes = 256u << 20, .slab_bytes = 8u << 20, .own_bytes = 256u << 10, .keep_own_bytes = (uint64_t)(cfg_get("MKW_PDIRECT_KEPT") ? atoi(cfg_get("MKW_PDIRECT_KEPT")) : 64) << 20,
                                 .sparse_bytes = 128ull << 30, .scratch_wave_bytes = 16u << 10, .scratch_waves = 512,
                                 .mem_event = cfg_get("MKW_PDIRECT_MEMTRACE") && (mem_out = fopen(cfg_get("MKW_PDIRECT_MEMTRACE"), "wb")) ? mem_event : NULL};
        PdirectResult r = pdirect_open(&dev, &c);
        if (r) rt_fatal("pdirect: opening the GPU: %s (%s)", pdirect_result_name(r), dev.error);
        const PdirectNvn2Host host = {.shader = shader, .log = line, .parallel = parallel, .guest_needed = guest_needed, .guest_watch = watch_add, .time_report = time_report, .passed = passes_at() > 1 ? pass_done : NULL, .timed = spans_every() ? spans_timed : NULL};
        const PdirectNvn2Config n = {.textures = 262144, .samplers = 4096, .parts = 16, .depth_minus_w = (uint8_t)(nvn_depth_minus_w() != 0), .keep_l2 = 1, .cull = cfg_get("MKW_PDIRECT_CULL") && atoi(cfg_get("MKW_PDIRECT_CULL")), .no_htile = passes_at() > 1, .time_spans = spans_every() > 0, .rbplus = 1, .write_back = 1, .gpu_upload = !(off & 2), .astc_bc1 = !(off & 1), .idle_images = cfg_get("MKW_PDIRECT_KEEP") ? (uint32_t)atoi(cfg_get("MKW_PDIRECT_KEEP")) : 0, .drop_pages = !(off & 4), .copy_uniforms = !(off & 8)};
        if ((r = pdirect_nvn2_open(&dev, &n, &host, &nvn2))) rt_fatal("pdirect: opening the adapter: %s (%s)", pdirect_result_name(r), dev.error);
        opened_minus_w = n.depth_minus_w;
        if ((r = pdirect_display_open(&dev, 3840, 2160))) rt_fatal("pdirect: opening the display: %s (%s)", pdirect_result_name(r), dev.error);
        if (!plat_thread_spawn(worker, NULL, "pdirect worker", 0)) rt_fatal("pdirect: cannot start the worker");
        if (!plat_thread_spawn(heap_thread, NULL, "pdirect heap", 0)) rt_log("pdirect: no thread for the title heap");
        rt_log("pdirect: started, depth %s", n.depth_minus_w ? "-w to w" : "0 to w");
        __atomic_store_n(&started, 1, __ATOMIC_RELEASE);
    }
    plat_mutex_unlock(&once);
}

// ---- the table ----
static tex_t *copy_tex(const tex_t *t) {
    tex_t *c = malloc(sizeof *c);
    if (!c) rt_fatal("pdirect: out of memory (a texture)");
    return *c = *t, c;
}
static void pd_texture_register(int id, const tex_t *t, const view_t *v) {
    Item it = {.kind = K_TEXREG, .id = id, .tex = copy_tex(t), .has_view = v != NULL};
    if (v) it.view = *v;
    put(&it);
}
static void pd_sampler_register(int id, const samp_par *s) { Item it = {.kind = K_SAMPREG, .id = id, .samp = *s}; put(&it); }
static void pd_texture_release(const tex_t *t) { if (started) { Item it = {.kind = K_RELEASE, .tex = copy_tex(t)}; put(&it); } }
static void pd_program_release(const prog_t *p) { (void)p; }           // found by serial, which no other program gets
static uint64_t pd_submit(const uint64_t *handles, int n) {
    Item it = {.kind = K_SUBMIT, .n = n, .submit_no = nvn_submit_count()};
    if (n > 0) {
        if (!(it.h = malloc((size_t)n * sizeof *it.h))) rt_fatal("pdirect: out of memory (a submission)");
        memcpy(it.h, handles, (size_t)n * sizeof *it.h);
    }
    return put(&it);
}
static uint64_t pd_submit_held(void **slot) {
    Item it = {.kind = K_SUBMIT, .submit_no = nvn_submit_count(), .held = calloc(1, sizeof(Held))};
    if (!it.held) rt_fatal("pdirect: out of memory (a submission)");
    *slot = it.held;
    return put(&it);
}
static void pd_held_fill(void *slot, const uint64_t *handles, int n) {
    Held *h = slot;
    uint64_t *c = n > 0 ? malloc((size_t)n * sizeof *c) : NULL;
    if (n > 0) { if (!c) rt_fatal("pdirect: out of memory (a submission)"); memcpy(c, handles, (size_t)n * sizeof *c); }
    plat_mutex_lock(&ql);
    h->h = c, h->n = n, h->submit_no = nvn_submit_count(), h->ready = 1;
    q_tell();
    plat_mutex_unlock(&ql);
}
static uint64_t pd_fence_done(void) {
    Moves m;
    m.n = 0;
    plat_mutex_lock(&ql);
    const uint32_t seen = started ? pdirect_fence_seen(&dev) : 0;
    while (done < issued && (int32_t)(seen - fence_of[(done + 1) % FENCES]) >= 0) reports_ended(done + 1, fence_of[(done + 1) % FENCES], &m), done++;
    const uint64_t d = done;
    plat_mutex_unlock(&ql);
    reports_move(&m);
    return d;
}
static int wait_issued(uint64_t value, uint64_t ns) {
    const uint64_t t0 = kern_now_ns();
    int ok = 1;
    plat_mutex_lock(&ql);
    while (issued < value && ok) {
        const uint64_t d = kern_now_ns() - t0;
        if (d >= ns || value > queued) ok = 0;
        else q_wait_ns(ns - d < 100000000u ? ns - d : 100000000u);
    }
    plat_mutex_unlock(&ql);
    return ok;
}
static int fence_wait_(uint64_t value, uint64_t ns) {
    const uint64_t t0 = kern_now_ns();
    if (pd_fence_done() >= value) return 1;
    if (!ns) return 0;
    const int sent = wait_issued(value, ns);
    uint64_t t = kern_now_ns(), over = 0;
    __atomic_fetch_add(&tr_issue_ns, t - t0, __ATOMIC_RELAXED);
    if (!sent) return 0;
    while (pd_fence_done() < value) {
        if (t - t0 >= ns) return 0;
        plat_wait_ns(50000);
        const uint64_t was = t;
        t = kern_now_ns(), over += t - was > 100000 ? t - was - 50000 : 0;
    }
    if (over) __atomic_fetch_add(&tr_over_ns, over, __ATOMIC_RELAXED);
    return 1;
}
static int pd_fence_wait(uint64_t value, uint64_t ns) {
    const uint64_t t0 = kern_now_ns();
    plat_mutex_lock(&ql);
    const int later = value > issued;                                    // of a submission that the worker has not sent yet
    if (later) hurry++, q_tell();
    plat_mutex_unlock(&ql);
    const int r = fence_wait_(value, ns);
    if (later) plat_mutex_lock(&ql), hurry--, plat_mutex_unlock(&ql);
    __atomic_fetch_add(&tr_fence_ns, kern_now_ns() - t0, __ATOMIC_RELAXED);
    return r;
}
static uint64_t pd_fence_queued(void) { return __atomic_load_n(&issued, __ATOMIC_ACQUIRE); }
static void pd_present(const tex_t *t, const int crop[4], uint64_t at_ns) {
    start();
    gfx_held_force();
    plat_mutex_lock(&ql);
    const uint64_t tr0 = kern_now_ns();
    while (presents_done + holding < presents_queued) q_wait();  // the game runs one frame ahead at most
    const uint64_t tr1 = kern_now_ns();
    // It waits for the screen, too, and not the worker: what the game submits next would stay behind this present for up to a frame,
    // and by then the game has written its buffers again.
    for (const uint64_t end = kern_now_ns() + 100000000u; front_waits && started && !pdirect_display_ready(&dev, count_queued ? (uint32_t)(presents_queued - presents_done) : 0) && kern_now_ns() < end;) {
        plat_mutex_unlock(&ql);
        plat_wait_ns(100000);
        plat_mutex_lock(&ql);
    }
    presents_queued++;
    plat_mutex_unlock(&ql);
    __atomic_fetch_add(&tr_prior_ns, tr1 - tr0, __ATOMIC_RELAXED), __atomic_fetch_add(&tr_ready_ns, kern_now_ns() - tr1, __ATOMIC_RELAXED);
    static uint64_t frame;
    perf_present(++frame);
    Item it = {.kind = K_PRESENT, .called = tr0, .tex = (tex_t *)t, .at = at_ns, .has_crop = crop != NULL};
    if (crop) memcpy(it.crop, crop, sizeof it.crop);
    put(&it);
}
static void pd_finish(void) {
    if (!started) return;
    drain();
    plat_mutex_lock(&al);
    check(pdirect_nvn2_finish(nvn2), "finish");
    plat_mutex_unlock(&al);
    pd_fence_done();
}
static void pd_read_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, uint8_t *dst, uint64_t row, uint64_t img) {
    static int said;
    uint32_t format, w, h;
    const uint32_t level = v ? (uint32_t)v->base_level : 0, layer = (uint32_t)r->zoffset;
    drain();
    plat_mutex_lock(&al);
    wrote_apply();
    const uint64_t bytes = pdirect_nvn2_read_image(nvn2, (const PdirectNvn2Tex *)t, level, layer, NULL, 0, &format, &w, &h);
    uint8_t *m = bytes && w && h ? malloc(bytes) : NULL;
    const int rows = r->height > 0 ? r->height : 1;
    if (m && pdirect_nvn2_read_image(nvn2, (const PdirectNvn2Tex *)t, level, layer, m, bytes, &format, &w, &h) && w == (uint32_t)(t->d.width >> level ? t->d.width >> level : 1)) {
        const uint64_t el = bytes / ((uint64_t)w * h);
        for (int y = 0; y < rows && (uint32_t)(y + r->yoffset) < h; y++)
            memcpy(dst + (uint64_t)y * row, m + ((uint64_t)(y + r->yoffset) * w + (uint64_t)r->xoffset) * el, el * (uint64_t)r->width < row ? el * (uint64_t)r->width : row);
    } else for (int z = 0; z < (r->depth > 0 ? r->depth : 1); z++) memset(dst + (uint64_t)z * img, 0, row * (uint64_t)rows);
    if (said++ < 40) rt_log("pdirect: ReadTexels %dx%dx%d of a %dx%d texture, format %#x: %s", r->width, r->height, r->depth, t->d.width, t->d.height, t->d.format, m ? "read" : "not there");
    free(m);
    plat_mutex_unlock(&al);
}
static void pd_write_texels(const tex_t *t, const view_t *v, const NVNcopyRegion *r, const uint8_t *src, uint64_t row, uint64_t img) {
    start();
    drain();
    plat_mutex_lock(&al);
    wrote_apply();
    check(pdirect_nvn2_write_texels(nvn2, (const PdirectNvn2Tex *)t, (const PdirectNvn2View *)v, (const PdirectNvn2CopyRegion *)r, src, row, img), "WriteTexels");
    plat_mutex_unlock(&al);
}
static void pd_guest_written(uint64_t addr, uint64_t size) {
    if (!started || !size) return;
    plat_mutex_lock(&wrote_lock);
    const uint32_t n = wrote_n;
    for (uint32_t i = n; i && i + 4 > n; i--)                            // mostly the next part of a buffer
        if (addr <= wrote[i - 1].end && addr + size >= wrote[i - 1].at) {
            if (addr < wrote[i - 1].at) wrote[i - 1].at = addr;
            if (addr + size > wrote[i - 1].end) wrote[i - 1].end = addr + size;
            plat_mutex_unlock(&wrote_lock);
            return;
        }
    if (n == wrote_cap) {
        const uint32_t cap = n ? 2 * n : 1024;
        void *p = realloc(wrote, cap * sizeof *wrote);
        if (!p) rt_fatal("pdirect: out of memory (%u writes of the game)", cap);
        wrote = p, wrote_cap = cap;
    }
    wrote[n].at = addr, wrote[n].end = addr + size;
    __atomic_store_n(&wrote_n, n + 1, __ATOMIC_RELEASE);
    plat_mutex_unlock(&wrote_lock);
}
// Buffers the GPU wrote are in the game's own memory already. Images are not: the adapter keeps them in its own layout.
static void pd_guest_read(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
static void pd_cpu_synced(uint64_t fence) { (void)fence; }

uint64_t pd_replayed_submits(void) { return __atomic_load_n(&submit_done, __ATOMIC_ACQUIRE); }

const GfxBackend gfx_pdirect_backend = {
    .name = "pdirect", .pool_init = pd_pool_init, .pool_fini = pd_pool_fini, .pool_map_virtual = pd_map_virtual,
    .texture_register = pd_texture_register, .sampler_register = pd_sampler_register, .texture_release = pd_texture_release,
    .program_release = pd_program_release, .submit = pd_submit, .submit_held = pd_submit_held, .held_fill = pd_held_fill,
    .fence_wait = pd_fence_wait, .fence_done = pd_fence_done, .fence_queued = pd_fence_queued, .fence_wait_issued = wait_issued,
    .present = pd_present, .finish = pd_finish, .read_texels = pd_read_texels, .write_texels = pd_write_texels,
    .guest_written = pd_guest_written, .guest_read = pd_guest_read, .cpu_synced = pd_cpu_synced,
};
#endif
