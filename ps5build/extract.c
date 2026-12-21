// tools/shaders/extract.py in C, for the console build: every GPU program of the game, from romfs/Shader/*.zs, the
// files under Effect/, Layout/ and Lib/ (not under a Shader/ folder), and the NSO images of exefs/main, sdk and
// subsdk*. Containers as extract.py opens them: zstd frames, SARC members (to depth 4), BNSH (tagged FSHA), agl
// packages (BAHS) and the ndsr upscaler's (NDSR). The Python is the reference: ps5build/check.py compares the sets.
// Byte ranges follow Python's slicing (clamped to the data) and its errors: where extract.py skips a whole BNSH on
// a bad record, so does this.
#include "extract.h"

#include <dirent.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <zstd.h>

#include "../ps5link/sha1.h"
#include "../rlift/nso.h"
#include "nup.h"
#include "../ps5link/zalloc.h"

#define CONTROL_SIZE 0xD8
#define SPH_SIZE 0x80
#define NOP_LOW16 0x7918
#define CODE_SIZE_AT 0x44
#define C1_AT 0x3C
#define MESH_GS_AT 0x64   // a mesh program's offset of its passthrough GS header (mesh_primitive_header)
static const uint8_t CONTROL_MAGIC[4] = {0x34, 0x12, 0x76, 0x98};

typedef struct {
    const uint8_t *p;
    size_t n;
} Bytes;

// data[a:b] as Python slices it: clamped to the data, empty when b <= a
static Bytes slice(Bytes d, uint64_t a, uint64_t b) {
    if (a > d.n) a = d.n;
    if (b > d.n) b = d.n;
    return (Bytes){d.p + a, b > a ? (size_t)(b - a) : 0};
}

// struct.unpack_from: 0 when it would read past the end (struct.error)
static int u16_at(Bytes d, uint64_t at, uint16_t *v) {
    if (at + 2 > d.n) return 0;
    *v = (uint16_t)(d.p[at] | d.p[at + 1] << 8);
    return 1;
}
static int u32_at(Bytes d, uint64_t at, uint32_t *v) {
    if (at + 4 > d.n) return 0;
    *v = (uint32_t)d.p[at] | (uint32_t)d.p[at + 1] << 8 | (uint32_t)d.p[at + 2] << 16 | (uint32_t)d.p[at + 3] << 24;
    return 1;
}
static int u64_at(Bytes d, uint64_t at, uint64_t *v) {
    uint32_t lo, hi;
    if (!u32_at(d, at, &lo) || !u32_at(d, at + 4, &hi)) return 0;
    *v = (uint64_t)hi << 32 | lo;
    return 1;
}

// data.find(sub, start, end): the first full match inside [start, end), or -1
static int64_t find(Bytes d, const void *sub, size_t sn, uint64_t start, uint64_t end) {
    if (end > d.n) end = d.n;
    if (start >= end || end - start < sn) return -1;
    const uint8_t *s = sub;
    for (uint64_t at = start; at + sn <= end; at++) {
        const uint8_t *x = memchr(d.p + at, s[0], (size_t)(end - sn + 1 - at));
        if (!x) return -1;
        at = (uint64_t)(x - d.p);
        if (!memcmp(x, s, sn)) return (int64_t)at;
    }
    return -1;
}

static const char *SPH_STAGES[16] = {NULL, "vs", "tcs", "tes?", "gs", "ps"};

// The stage a Maxwell-style SPH names (type 1 VTG / 2 PS, version 4), or NULL for bare code.
static const char *sph_stage(Bytes code) {
    uint32_t w;
    if (!u32_at(code, 0, &w)) return NULL;
    if (((w & 0x1F) != 1 && (w & 0x1F) != 2) || ((w >> 5) & 0x1F) != 4) return NULL;
    return SPH_STAGES[(w >> 10) & 0xF];
}

// Where the program ends: its first all-zero 128-bit word, or a program header right after NOP padding.
static size_t trim(Bytes code, const char *stage) {
    static const uint8_t zero[16];
    size_t start = !strcmp(stage, "cs") ? 0 : SPH_SIZE;
    for (size_t at = start; at < code.n; at += 16) {
        Bytes word = slice(code, at, at + 16);
        if (word.n == 16 && !memcmp(word.p, zero, 16)) return at;
        uint16_t prev;
        int after_nop = at > start && u16_at(code, at - 16, &prev) && prev == NOP_LOW16;
        if (after_nop && sph_stage(word)) return at;
    }
    return code.n;
}

// ---- the set ----

static uint8_t *copy(Bytes b) {
    uint8_t *c = malloc(b.n ? b.n : 1);
    memcpy(c, b.p, b.n);
    return c;
}

static void set_grow(ShaderSet *s) {
    size_t ns = s->nslot ? s->nslot * 2 : 4096;
    size_t *sl = zcalloc(ns, sizeof *sl);
    for (size_t i = 0; i < s->n; i++) {
        size_t h;
        memcpy(&h, s->v[i].sha1, sizeof h);
        h &= ns - 1;
        while (sl[h]) h = (h + 1) & (ns - 1);
        sl[h] = i + 1;
    }
    free(s->slot);
    s->slot = sl, s->nslot = ns;
}

// One stage as extract.py's main loop takes it: stage, c[1] from the untrimmed code, trim, key; kept if new.
static void add_stage(ShaderSet *s, const char *slot_stage, Bytes ctl, Bytes code) {
    const char *stage = sph_stage(code);
    if (!stage) stage = slot_stage ? slot_stage : "cs";
    Bytes c1 = {NULL, 0};
    uint32_t size, off;
    if (u32_at(ctl, C1_AT, &size) && u32_at(ctl, C1_AT + 4, &off) && size && (uint64_t)off + size <= code.n)
        c1 = slice(code, off, (uint64_t)off + size);
    // mesh_primitive_header: the header of the per-primitive outputs, past the mesh program's code
    Bytes gsph = {NULL, 0};
    if (u32_at(ctl, MESH_GS_AT, &off) && ctl.p[0x56] == 7 && off && (uint64_t)off + SPH_SIZE <= code.n)
        gsph = slice(code, off, (uint64_t)off + SPH_SIZE);
    code.n = trim(code, stage);
    Sha1 h;
    uint8_t key[20];
    pl_sha1_init(&h);
    pl_sha1_update(&h, ctl.p, ctl.n);
    pl_sha1_update(&h, code.p, code.n);
    pl_sha1_final(&h, key);
    if ((s->n + 1) * 2 > s->nslot) set_grow(s);
    size_t i;
    memcpy(&i, key, sizeof i);
    i &= s->nslot - 1;
    for (; s->slot[i]; i = (i + 1) & (s->nslot - 1))
        if (!memcmp(s->v[s->slot[i] - 1].sha1, key, 20)) return;
    if (s->n == s->cap) s->v = realloc(s->v, sizeof *s->v * (s->cap = s->cap ? s->cap * 2 : 4096));
    ShaderStage *st = &s->v[s->n];
    memset(st, 0, sizeof *st);
    memcpy(st->sha1, key, 20);
    snprintf(st->stage, sizeof st->stage, "%s", stage);
    st->ctl = copy(ctl), st->ctl_len = ctl.n;
    st->code = copy(code), st->code_len = code.n;
    if (c1.n) st->c1 = copy(c1), st->c1_len = c1.n;
    if (gsph.n) st->gsph = copy(gsph), st->gsph_len = gsph.n;
    s->slot[i] = ++s->n;
}

// ---- containers ----

typedef struct {
    Bytes ctl, code;
    const char *slot_stage;
} Found;

typedef struct {
    Found *v;
    size_t n, cap;
} FoundList;

static void found_add(FoundList *l, const char *slot_stage, Bytes ctl, Bytes code) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (l->cap = l->cap ? l->cap * 2 : 64));
    l->v[l->n++] = (Found){ctl, code, slot_stage};
}

// bnsh_stages: every stage of one BNSH, or none if any record does not read (extract.py builds the list inside its
// try, so one bad record drops the whole BNSH)
static void bnsh_stages(ShaderSet *s, Bytes b) {
    static const uint64_t rel[6] = {0x08, 0x10, 0x18, 0x20, 0x28, 0x30};
    static const char *slot[6] = {"vs", "tcs", "tes", "gs", "ps", "cs"};
    uint32_t size, count;
    uint64_t variations;
    if (b.n < 0x64 || memcmp(b.p, "BNSH", 4) || b.p[12] != 0xff || b.p[13] != 0xfe || memcmp(b.p + 0x60, "grsc", 4))
        return;
    if (!u32_at(b, 28, &size)) return;
    b = slice(b, 0, size);
    if (!u32_at(b, 124, &count) || !u64_at(b, 128, &variations)) return;
    FoundList l = {0};
    for (uint32_t i = 0; i < count; i++) {
        uint64_t program;
        if (!u64_at(b, variations + (uint64_t)i * 64 + 16, &program)) goto bad;
        for (int k = 0; k < 6; k++) {
            uint64_t rec, ctl_off, code_off;
            uint32_t code_size, ctl_size;
            if (!u64_at(b, program + rel[k], &rec)) goto bad;
            if (!rec) continue;
            if (!u64_at(b, rec + 8, &ctl_off) || !u64_at(b, rec + 16, &code_off) || !u32_at(b, rec + 24, &code_size) ||
                !u32_at(b, rec + 28, &ctl_size))
                goto bad;
            Bytes ctl = slice(b, ctl_off, ctl_off + ctl_size);
            if (ctl.n < 4 || memcmp(ctl.p, CONTROL_MAGIC, 4)) goto bad;
            found_add(&l, slot[k], ctl, slice(b, code_off, code_off + code_size));
        }
    }
    for (size_t i = 0; i < l.n; i++) add_stage(s, l.v[i].slot_stage, l.v[i].ctl, l.v[i].code);
bad:
    free(l.v);
}

typedef struct {
    uint64_t code_off;
    Bytes ctl;
} Rec;

static int cmp_rec(const void *a, const void *b) {
    uint64_t x = ((const Rec *)a)->code_off, y = ((const Rec *)b)->code_off;
    return (x > y) - (x < y);
}

// sharcb_stages: an agl package's records <u64 code offset in pool, u32 control size 0xd8, i32 control offset>
static void sharcb_stages(ShaderSet *s, Bytes d) {
    uint32_t start, pool_size, pool;
    if (!u32_at(d, 20, &start) || !u32_at(d, 24, &pool_size) || !u32_at(d, 28, &pool)) return;
    uint8_t size_word[4] = {CONTROL_SIZE, 0, 0, 0};
    Rec *recs = NULL;
    size_t n = 0, cap = 0;
    int64_t at = start;
    while ((at = find(d, size_word, 4, (uint64_t)at, pool)) >= 0) {
        int64_t rec = at - 8;
        at += 4;
        if (rec < (int64_t)start || rec % 4) continue;
        uint64_t code_off;
        uint32_t rel;
        if (!u64_at(d, (uint64_t)rec, &code_off) || !u32_at(d, (uint64_t)rec + 12, &rel)) {
            free(recs);
            return;
        }
        int64_t ctl_at = rec + (int32_t)rel;
        if (!((int64_t)start <= ctl_at && ctl_at <= (int64_t)pool - CONTROL_SIZE) || code_off >= pool_size) continue;
        Bytes ctl = slice(d, (uint64_t)ctl_at, (uint64_t)ctl_at + CONTROL_SIZE);
        if (ctl.n < 4 || memcmp(ctl.p, CONTROL_MAGIC, 4)) continue;
        int seen = 0;
        for (size_t k = 0; k < n && !seen; k++) seen = recs[k].code_off == code_off;
        if (seen) continue;
        if (n == cap) recs = realloc(recs, sizeof *recs * (cap = cap ? cap * 2 : 64));
        recs[n++] = (Rec){code_off, ctl};
    }
    qsort(recs, n, sizeof *recs, cmp_rec);
    for (size_t k = 0; k < n; k++) {
        uint32_t size;
        if (!u32_at(recs[k].ctl, CODE_SIZE_AT, &size)) continue;
        if (recs[k].code_off + size > pool_size) break;   // extract.py raises here and stops the file
        add_stage(s, NULL, recs[k].ctl,
                  slice(d, (uint64_t)pool + recs[k].code_off, (uint64_t)pool + recs[k].code_off + size));
    }
    free(recs);
}

// ndsr_stages: controls found by magic, each control's record by its offset before the first control
static void ndsr_stages(ShaderSet *s, Bytes d) {
    int64_t *controls = NULL;
    size_t n = 0, cap = 0;
    for (int64_t at = 0; (at = find(d, CONTROL_MAGIC, 4, (uint64_t)at, d.n)) >= 0; at += 4) {
        if (n == cap) controls = realloc(controls, sizeof *controls * (cap = cap ? cap * 2 : 64));
        controls[n++] = at;
    }
    for (size_t k = 0; k < n; k++) {
        uint8_t want[4] = {(uint8_t)controls[k], (uint8_t)(controls[k] >> 8), (uint8_t)(controls[k] >> 16),
                           (uint8_t)(controls[k] >> 24)};
        int64_t rec = find(d, want, 4, 0x10, (uint64_t)controls[0]);
        uint32_t code_off, size;
        if (rec < 0 || rec % 4) continue;
        if (!u32_at(d, (uint64_t)rec + 8, &code_off)) break;
        Bytes ctl = slice(d, (uint64_t)controls[k], (uint64_t)controls[k] + CONTROL_SIZE);
        if (!u32_at(ctl, CODE_SIZE_AT, &size)) break;
        add_stage(s, NULL, ctl, slice(d, code_off, (uint64_t)code_off + size));
    }
    free(controls);
}

static void containers(ShaderSet *s, Bytes d, int depth);

// sarc_members, then containers() of each; 0 when the SARC does not read back (extract.py then scans its bytes)
static int sarc(ShaderSet *s, Bytes d, int depth) {
    uint16_t header, count;
    uint32_t data_start;
    if (!u16_at(d, 4, &header) || !u32_at(d, 12, &data_start) || !u16_at(d, (uint64_t)header + 6, &count)) return 0;
    uint64_t names = (uint64_t)header + 12 + (uint64_t)count * 16 + 8;
    Bytes *members = zcalloc(count + 1u, sizeof *members);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t attr, lo, hi;
        uint64_t e = (uint64_t)header + 12 + (uint64_t)i * 16;
        if (!u32_at(d, e + 4, &attr) || !u32_at(d, e + 8, &lo) || !u32_at(d, e + 12, &hi)) return free(members), 0;
        uint64_t off = names + (uint64_t)(attr & 0xFFFFFF) * 4;
        if (off >= d.n || !memchr(d.p + off, 0, d.n - off)) return free(members), 0;   // data.index(0) fails
        members[i] = slice(d, (uint64_t)data_start + lo, (uint64_t)data_start + hi);
    }
    if (!count) return free(members), 0;
    for (uint32_t i = 0; i < count; i++) containers(s, members[i], depth + 1);
    free(members);
    return 1;
}

// zstd.decompress: every frame in d, one after the other; NULL on an error or a cut frame
static uint8_t *unzstd(Bytes d, size_t *len) {
    ZSTD_DStream *z = ZSTD_createDStream();
    size_t cap = d.n * 4 + 65536, n = 0;
    uint8_t *out = malloc(cap);
    ZSTD_inBuffer in = {d.p, d.n, 0};
    for (;;) {
        if (n == cap) out = realloc(out, cap *= 2);
        ZSTD_outBuffer ob = {out, cap, n};
        size_t r = ZSTD_decompressStream(z, &ob, &in);
        int stuck = in.pos == in.size && ob.pos < cap && r != 0;   // input used up inside a frame
        n = ob.pos;
        if (ZSTD_isError(r) || stuck) {
            free(out);
            out = NULL;
            break;
        }
        if (in.pos == in.size && r == 0) break;
    }
    ZSTD_freeDStream(z);
    *len = n;
    return out;
}

// containers(): every BNSH and agl package in data, opening zstd frames and SARC members
static void containers(ShaderSet *s, Bytes d, int depth) {
    uint8_t *own = NULL;
    if (d.n >= 4 && !memcmp(d.p, "\x28\xb5\x2f\xfd", 4)) {
        size_t n;
        own = unzstd(d, &n);
        if (!own) return;
        d = (Bytes){own, n};
    }
    if (d.n >= 4 && !memcmp(d.p, "SARC", 4) && depth < 4 && sarc(s, d, depth)) {
        free(own);
        return;
    }
    static const uint8_t bnsh[8] = {'B', 'N', 'S', 'H', 0, 0, 0, 0};
    for (int64_t pos = 0; (pos = find(d, bnsh, 8, (uint64_t)pos, d.n)) >= 0; pos += 8) {
        uint32_t size = 0;
        if ((uint64_t)pos + 32 <= d.n) u32_at(d, (uint64_t)pos + 28, &size);
        if (size > 0x60 && size <= d.n - (uint64_t)pos && !memcmp(d.p + pos + 0x60, "grsc", 4))
            bnsh_stages(s, slice(d, (uint64_t)pos, (uint64_t)pos + size));
    }
    if (d.n >= 4 && !memcmp(d.p, "BAHS", 4)) sharcb_stages(s, d);
    else if (d.n >= 4 && !memcmp(d.p, "NDSR", 4)) ndsr_stages(s, d);
    free(own);
}

// ---- the files ----

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(l > 0 ? (size_t)l : 1);
    *len = fread(b, 1, l > 0 ? (size_t)l : 0, f);
    fclose(f);
    return b;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

typedef struct {
    char **v;
    size_t n, cap;
} Names;

static void names_add(Names *l, const char *s) {
    if (l->n == l->cap) l->v = realloc(l->v, sizeof *l->v * (l->cap = l->cap ? l->cap * 2 : 256));
    l->v[l->n++] = strdup(s);
}

// every regular file under dir (relative path rel), skipping any folder named Shader, sorted per folder
static void walk(const char *root, const char *rel, Names *out) {
    char path[4200];
    snprintf(path, sizeof path, "%s/%s", root, rel);
    DIR *d = opendir(path);
    if (!d) return;
    Names here = {0};
    struct dirent *e;
    while ((e = readdir(d)))
        if (e->d_name[0] != '.' || (e->d_name[1] && (e->d_name[1] != '.' || e->d_name[2]))) names_add(&here, e->d_name);
    closedir(d);
    qsort(here.v, here.n, sizeof *here.v, cmp_str);
    for (size_t i = 0; i < here.n; i++) {
        char r[4200], full[4200];
        snprintf(r, sizeof r, "%s/%s", rel, here.v[i]);
        snprintf(full, sizeof full, "%s/%s", root, r);
        struct stat st;
        if (!stat(full, &st)) {
            if (S_ISDIR(st.st_mode)) {
                if (strcmp(here.v[i], "Shader")) walk(root, r, out);
            } else if (S_ISREG(st.st_mode)) names_add(out, r);
        }
        free(here.v[i]);
    }
    free(here.v);
}

static int top_dir(const char *rel) {
    static const char *dirs[3] = {"Effect/", "Layout/", "Lib/"};
    for (int i = 0; i < 3; i++)
        if (!strncmp(rel, dirs[i], strlen(dirs[i]))) return 1;
    return 0;
}

int extract_shaders(const char *romfs, const char *exefs, ShaderSet *s, char *err, size_t errn) {
    memset(s, 0, sizeof *s);
    struct stat st;
    if (stat(romfs, &st)) return snprintf(err, errn, "no RomFS at %s", romfs), -1;
    if (S_ISREG(st.st_mode)) {   // a .nup package
        Nup nup;
        if (nupk_open(&nup, romfs, err, errn)) return -1;
        for (int pass = 0; pass < 2; pass++)   // romfs/Shader/*.zs first, then Effect/, Layout/ and Lib/
            for (size_t i = 0; i < nup.nromfs; i++) {
                const char *p = nup.romfs[i].path;
                size_t l = strlen(p);
                int shader = !strncmp(p, "Shader/", 7) && !strchr(p + 7, '/') && l > 3 && !strcmp(p + l - 3, ".zs");
                int other = top_dir(p) && strncmp(p, "Shader/", 7) && !strstr(p, "/Shader/");
                if (pass == 0 ? !shader : !other) continue;
                size_t n;
                uint8_t *b = nupk_read(&nup, &nup.romfs[i], &n, err, errn);
                if (!b) return nupk_close(&nup), -1;
                s->files++, s->bytes += n;
                containers(s, (Bytes){b, n}, 0);
                free(b);
            }
        nupk_close(&nup);
    } else {
        Names files = {0};
        char path[4200];
        snprintf(path, sizeof path, "%s/Shader", romfs);
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            Names sh = {0};
            while ((e = readdir(d))) {
                size_t l = strlen(e->d_name);
                if (l > 3 && !strcmp(e->d_name + l - 3, ".zs")) {
                    char r[4200];
                    snprintf(r, sizeof r, "Shader/%s", e->d_name);
                    names_add(&sh, r);
                }
            }
            closedir(d);
            qsort(sh.v, sh.n, sizeof *sh.v, cmp_str);
            for (size_t i = 0; i < sh.n; i++) names_add(&files, sh.v[i]), free(sh.v[i]);
            free(sh.v);
        }
        walk(romfs, "Effect", &files);
        walk(romfs, "Layout", &files);
        walk(romfs, "Lib", &files);
        for (size_t i = 0; i < files.n; i++) {
            snprintf(path, sizeof path, "%s/%s", romfs, files.v[i]);
            size_t n;
            uint8_t *b = read_file(path, &n);
            if (b) {
                s->files++, s->bytes += n;
                containers(s, (Bytes){b, n}, 0);
                free(b);
            }
            free(files.v[i]);
        }
        free(files.v);
    }
    // the NSO images: main keeps two BNSH of its own
    DIR *d = opendir(exefs);
    if (!d) return snprintf(err, errn, "cannot open %s", exefs), -1;
    Names mods = {0};
    struct dirent *e;
    while ((e = readdir(d)))
        if (!strcmp(e->d_name, "main") || !strcmp(e->d_name, "sdk") || !strncmp(e->d_name, "subsdk", 6))
            names_add(&mods, e->d_name);
    closedir(d);
    qsort(mods.v, mods.n, sizeof *mods.v, cmp_str);
    int rc = 0;
    for (size_t i = 0; i < mods.n; i++) {
        char path[4200];
        snprintf(path, sizeof path, "%s/%s", exefs, mods.v[i]);
        Nso nso;
        if (!rc && nso_load(&nso, path, err, errn) == 0) {
            s->files++, s->bytes += nso.size;
            containers(s, (Bytes){nso.image, nso.size}, 0);
            nso_free(&nso);
        }
        free(mods.v[i]);
    }
    free(mods.v);
    return rc;
}

void shader_set_free(ShaderSet *s) {
    for (size_t i = 0; i < s->n; i++) free(s->v[i].ctl), free(s->v[i].code), free(s->v[i].c1), free(s->v[i].gsph);
    free(s->v), free(s->slot);
    memset(s, 0, sizeof *s);
}
