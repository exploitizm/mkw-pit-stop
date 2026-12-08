// A mod's zip (gb_zip.h): central directory, layout, and the RomFS part unpacked. Inflate is stb_image's zlib decoder
// (runtime/third_party/stb, MIT or public domain), compiled here with its functions static so it cannot clash with
// the start screen's own copy.
#include "gb_zip.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gb_hash.h"
#include "platform/platform.h"
#include "sha256.h"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG   // the zlib decoder comes with PNG; no other image code is wanted here
#define STBI_NO_STDIO
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#endif
#include "third_party/stb/stb_image.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static int read_at(const GbZip *z, void *buf, uint32_t n, uint64_t off) {
    if (off > z->size || n > z->size - off) return 0;
    uint8_t *p = buf;
    while (n) {
        int64_t got = plat_file_pread(z->f, p, n, off);
        if (got <= 0) return 0;
        p += got, off += (uint64_t)got, n -= (uint32_t)got;
    }
    return 1;
}

int gb_zip_name_safe(const char *name) {
    if (!name || !*name || *name == '/' || strlen(name) >= GB_ZIP_NAME_MAX) return 0;
    for (const unsigned char *c = (const unsigned char *)name; *c; c++)
        if (*c < 0x20 || *c == 0x7f || *c == ':' || *c == '\\') return 0;
    for (const char *part = name; *part;) {
        const char *end = strchr(part, '/');
        size_t len = end ? (size_t)(end - part) : strlen(part);
        if (!len && end && end[1]) return 0;   // "a//b"
        if ((len == 1 && part[0] == '.') || (len == 2 && part[0] == '.' && part[1] == '.')) return 0;
        if (!end) break;
        part = end + 1;
    }
    return 1;
}

static void set_why(char *why, size_t cap, const char *fmt, const char *detail) {
    if (why && cap) snprintf(why, cap, fmt, detail ? detail : "");
}

int gb_zip_open(GbZip *z, const char *path, char *why, size_t why_cap) {
    memset(z, 0, sizeof *z);
    z->f = plat_file_open(path);
    if (!z->f) {
        set_why(why, why_cap, "cannot open %s", path);
        return GB_ZIP_ERR_IO;
    }
    int64_t size = plat_file_size(path);
    if (size < 22) {
        set_why(why, why_cap, "not a zip (%s)", "too short");
        gb_zip_close(z);
        return GB_ZIP_ERR_FORMAT;
    }
    z->size = (uint64_t)size;
    // the end of central directory record: in the last 22 + 65535 bytes
    uint32_t tail = z->size < 22 + 65535 ? (uint32_t)z->size : 22 + 65535;
    uint8_t *buf = malloc(tail);
    int rc = GB_ZIP_ERR_FORMAT;
    if (!buf || !read_at(z, buf, tail, z->size - tail)) {
        free(buf);
        set_why(why, why_cap, "cannot read %s", path);
        gb_zip_close(z);
        return GB_ZIP_ERR_IO;
    }
    int64_t eocd = -1;
    for (int64_t i = (int64_t)tail - 22; i >= 0; i--)
        if (rd32(buf + i) == 0x06054b50 && (uint64_t)i + 22 + rd16(buf + i + 20) <= tail) {
            eocd = i;
            break;
        }
    uint8_t *cd = NULL;
    if (eocd < 0) {
        set_why(why, why_cap, "not a zip (%s)", "no end record");
        goto fail;
    }
    {
        const uint8_t *e = buf + eocd;
        uint32_t count = rd16(e + 10), cd_size = rd32(e + 12), cd_off = rd32(e + 16);
        if (rd16(e + 4) || rd16(e + 6) || rd16(e + 8) != count) {
            set_why(why, why_cap, "%s", "a split (multi-disk) zip");
            goto fail;
        }
        if (count == 0xffff || cd_size == 0xffffffffu || cd_off == 0xffffffffu) {
            rc = GB_ZIP_ERR_BIG;
            set_why(why, why_cap, "%s", "a zip64 archive");
            goto fail;
        }
        if (count > GB_ZIP_MAX_FILES) {
            rc = GB_ZIP_ERR_BIG;
            set_why(why, why_cap, "%s", "too many files");
            goto fail;
        }
        if ((uint64_t)cd_off + cd_size > z->size || cd_size > (64u << 20)) {
            set_why(why, why_cap, "%s", "the central directory lies outside the file");
            goto fail;
        }
        cd = malloc(cd_size ? cd_size : 1);
        z->e = calloc(count ? count : 1, sizeof *z->e);
        if (!cd || !z->e) {
            rc = GB_ZIP_ERR_IO;
            set_why(why, why_cap, "%s", "out of memory");
            goto fail;
        }
        if (!read_at(z, cd, cd_size, cd_off)) {
            rc = GB_ZIP_ERR_IO;
            set_why(why, why_cap, "%s", "cannot read the central directory");
            goto fail;
        }
        uint64_t total = 0;
        uint32_t at = 0;
        for (uint32_t i = 0; i < count; i++) {
            if (at + 46 > cd_size || rd32(cd + at) != 0x02014b50) {
                set_why(why, why_cap, "%s", "a damaged central directory");
                goto fail;
            }
            const uint8_t *h = cd + at;
            uint16_t made = rd16(h + 4), flags = rd16(h + 8), method = rd16(h + 10);
            uint32_t crc = rd32(h + 16), csize = rd32(h + 20), usize = rd32(h + 24);
            uint16_t nlen = rd16(h + 28), xlen = rd16(h + 30), clen = rd16(h + 32);
            uint32_t ext = rd32(h + 38), local = rd32(h + 42);
            if ((uint64_t)at + 46 + nlen + xlen + clen > cd_size) {
                set_why(why, why_cap, "%s", "a damaged central directory");
                goto fail;
            }
            if (csize == 0xffffffffu || usize == 0xffffffffu || local == 0xffffffffu) {
                rc = GB_ZIP_ERR_BIG;
                set_why(why, why_cap, "%s", "zip64 entries");
                goto fail;
            }
            if (nlen == 0 || nlen >= GB_ZIP_NAME_MAX) {
                rc = GB_ZIP_ERR_UNSAFE;
                set_why(why, why_cap, "%s", "an empty or too long name");
                goto fail;
            }
            GbZipEntry *en = &z->e[z->n];
            memcpy(en->name, h + 46, nlen);
            en->name[nlen] = 0;
            if (memchr(en->name, 0, nlen)) {
                rc = GB_ZIP_ERR_UNSAFE;
                set_why(why, why_cap, "%s", "a name with a NUL byte");
                goto fail;
            }
            for (char *c = en->name; *c; c++)
                if (*c == '\\') *c = '/';   // a Windows zip's separators (and "..\\..\\x" with them)
            int dir = en->name[nlen - 1] == '/';
            char check[GB_ZIP_NAME_MAX];
            snprintf(check, sizeof check, "%s", en->name);
            if (dir) check[nlen - 1] = 0;
            if ((check[0] && !gb_zip_name_safe(check)) || (!check[0] && !dir) || (check[0] && check[1] == ':')) {
                rc = GB_ZIP_ERR_UNSAFE;
                set_why(why, why_cap, "unsafe name %s", en->name);
                goto fail;
            }
            if ((made >> 8) == 3 && ((ext >> 16) & 0170000) == 0120000) {   // a Unix symbolic link
                rc = GB_ZIP_ERR_UNSAFE;
                set_why(why, why_cap, "a symbolic link %s", en->name);
                goto fail;
            }
            if (flags & 1) {
                rc = GB_ZIP_ERR_METHOD;
                set_why(why, why_cap, "an encrypted entry %s", en->name);
                goto fail;
            }
            at += 46u + nlen + xlen + clen;
            if (dir) continue;
            if ((uint64_t)local + 30 > z->size) {
                set_why(why, why_cap, "%s", "an entry outside the file");
                goto fail;
            }
            en->crc = crc, en->csize = csize, en->usize = usize, en->local = local;
            en->method = method, en->flags = flags;
            total += usize;
            if (total > GB_ZIP_MAX_BYTES) {
                rc = GB_ZIP_ERR_BIG;
                set_why(why, why_cap, "%s", "over 4 GiB unpacked");
                goto fail;
            }
            z->n++;
        }
    }
    free(cd);
    free(buf);
    return GB_ZIP_OK;
fail:
    free(cd);
    free(buf);
    gb_zip_close(z);
    return rc;
}

void gb_zip_close(GbZip *z) {
    if (z->f) plat_file_close(z->f);
    free(z->e);
    memset(z, 0, sizeof *z);
}

// ---- layout
// The game's top-level RomFS folders (Mario Kart World 1.0.0 and 1.8.0), plus Course/Driver/Param, which mods name:
// a bare RomFS mod puts these at its archive's top or under one or two wrapping folders.
static const char *const ROMFS_TOPS[] = {
    "AI", "AS", "AnimationEvent", "Bake", "Banc", "Byml", "Cull", "ELink2", "Effect", "Env", "Foliage", "Font",
    "GameData", "Grass", "Layout", "Lib", "Logic", "Mals", "Model", "Movie", "Phive", "RSDB", "Rumble", "SLink2",
    "Shader", "Sound", "StaffGhost", "System", "TerrainArc", "Tex", "UI", "Course", "Driver", "Param",
};

static int eq_ci(const char *a, size_t an, const char *b) {
    size_t bn = strlen(b);
    if (an != bn) return 0;
    for (size_t i = 0; i < an; i++) {
        char x = a[i] >= 'A' && a[i] <= 'Z' ? (char)(a[i] + 32) : a[i];
        char y = b[i] >= 'A' && b[i] <= 'Z' ? (char)(b[i] + 32) : b[i];
        if (x != y) return 0;
    }
    return 1;
}

typedef struct { const char *p; size_t n; } Part;

static int split(const char *name, Part *parts, int max) {
    int n = 0;
    for (const char *s = name; *s && n < max;) {
        const char *e = strchr(s, '/');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        if (len) parts[n++] = (Part){s, len};
        if (!e) break;
        s = e + 1;
    }
    return n;
}

// macOS' resource forks and dot folders/files are not part of a mod (import.py skips them too).
static int skipped(const Part *parts, int n) {
    for (int i = 0; i < n; i++)
        if (parts[i].p[0] == '.' || eq_ci(parts[i].p, parts[i].n, "__MACOSX")) return 1;
    return 0;
}

static int code_file(const Part *last) {
    static const char *const exts[] = {".ips", ".pchtxt", ".nso", ".nro"};
    for (size_t k = 0; k < sizeof exts / sizeof *exts; k++) {
        size_t en = strlen(exts[k]);
        if (last->n > en && eq_ci(last->p + last->n - en, en, exts[k])) return 1;
    }
    return last->n >= 6 && eq_ci(last->p, 6, "subsdk");
}

static int add_root(GbZipRoot *roots, int *n, int max, const char *name, size_t prefix_len, int bare) {
    if (prefix_len >= sizeof roots[0].prefix) return -1;
    for (int i = 0; i < *n; i++)
        if (strlen(roots[i].prefix) == prefix_len && !strncmp(roots[i].prefix, name, prefix_len) && roots[i].bare == bare)
            return i;
    if (*n >= max) return -1;
    GbZipRoot *r = &roots[(*n)++];
    memset(r, 0, sizeof *r);
    memcpy(r->prefix, name, prefix_len);
    r->prefix[prefix_len] = 0;
    r->bare = bare;
    return *n - 1;
}

static int depth_of(const char *prefix) {
    int d = *prefix ? 1 : 0;
    for (; *prefix; prefix++) d += *prefix == '/';
    return d;
}

int gb_zip_layout(const GbZip *zc, GbZipRoot *roots, int max) {
    GbZip *z = (GbZip *)zc;
    int n = 0;
    z->loose_code = 0;
    enum { PARTS = 64 };
    Part parts[PARTS];
    // roots that hold romfs/, exefs/ or plugin/
    for (uint32_t i = 0; i < z->n; i++) {
        int np = split(z->e[i].name, parts, PARTS);
        if (!np || skipped(parts, np)) continue;
        int found = 0;
        for (int c = 0; c < np - 1; c++) {
            int kind = eq_ci(parts[c].p, parts[c].n, "romfs") ? 1 : eq_ci(parts[c].p, parts[c].n, "exefs") ? 2
                     : eq_ci(parts[c].p, parts[c].n, "plugin") ? 3 : 0;
            if (!kind) continue;
            size_t plen = c ? (size_t)(parts[c - 1].p + parts[c - 1].n - z->e[i].name) : 0;
            int r = add_root(roots, &n, max, z->e[i].name, plen, 0);
            if (r >= 0) {
                if (kind == 1) roots[r].romfs_files++, roots[r].romfs_bytes += z->e[i].usize;
                else if (kind == 2) roots[r].exefs_files++;
                else roots[r].plugin_files++;
            }
            found = 1;
            break;
        }
        if (!found && code_file(&parts[np - 1])) z->loose_code++;
    }
    if (n) goto sort;
    // bare RomFS mods: the game's own top folders at most two levels down
    for (uint32_t i = 0; i < z->n; i++) {
        int np = split(z->e[i].name, parts, PARTS);
        if (!np || skipped(parts, np)) continue;
        for (int c = 0; c < np - 1 && c <= 2; c++) {
            int top = 0;
            for (size_t k = 0; k < sizeof ROMFS_TOPS / sizeof *ROMFS_TOPS && !top; k++)
                top = eq_ci(parts[c].p, parts[c].n, ROMFS_TOPS[k]);
            if (!top) continue;
            size_t plen = c ? (size_t)(parts[c - 1].p + parts[c - 1].n - z->e[i].name) : 0;
            int r = add_root(roots, &n, max, z->e[i].name, plen, 1);
            if (r >= 0) roots[r].romfs_files++, roots[r].romfs_bytes += z->e[i].usize;
            break;
        }
    }
sort:
    for (int i = 0; i < n; i++)   // shallowest first, then by name: a stable order for the variant list
        for (int k = i + 1; k < n; k++) {
            int di = depth_of(roots[i].prefix), dk = depth_of(roots[k].prefix);
            if (dk < di || (dk == di && strcmp(roots[k].prefix, roots[i].prefix) < 0)) {
                GbZipRoot t = roots[i];
                roots[i] = roots[k];
                roots[k] = t;
            }
        }
    return n;
}

int gb_zip_compat(const GbZip *z, const GbZipRoot *r) {
    uint32_t code = (r ? r->exefs_files + r->code_files : 0) + z->loose_code;
    if (r && r->romfs_files) return code ? GB_COMPAT_MIXED : GB_COMPAT_ROMFS;
    if (code) return GB_COMPAT_CODE;
    if (r && r->plugin_files) return GB_COMPAT_PLUGIN;
    return GB_COMPAT_EMPTY;
}

// ---- unpacking
// The path inside the RomFS of entry e under root r, or NULL when e is not one of r's RomFS files.
static const char *romfs_rel(const GbZipEntry *e, const GbZipRoot *r) {
    const char *s = e->name;
    size_t pl = strlen(r->prefix);
    if (pl) {
        if (strncmp(s, r->prefix, pl) || s[pl] != '/') return NULL;
        s += pl + 1;
    }
    while (*s == '/') s++;
    if (!r->bare) {
        const char *slash = strchr(s, '/');
        if (!slash || !eq_ci(s, (size_t)(slash - s), "romfs")) return NULL;
        s = slash + 1;
        while (*s == '/') s++;
    }
    Part parts[64];
    int np = split(s, parts, 64);
    if (!np || skipped(parts, np)) return NULL;
    if (!strcmp(s, "manifest.tsv")) return NULL;   // a shipped manifest is rewritten
    return s;
}

static int cmp_ci(const void *a, const void *b) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    for (;; x++, y++) {
        int cx = *x >= 'A' && *x <= 'Z' ? *x + 32 : (unsigned char)*x;
        int cy = *y >= 'A' && *y <= 'Z' ? *y + 32 : (unsigned char)*y;
        if (cx != cy || !cx) return cx - cy;
    }
}

static void hex32(const uint8_t d[32], char out[65]) {
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) out[2 * i] = hx[d[i] >> 4], out[2 * i + 1] = hx[d[i] & 15];
    out[64] = 0;
}

static int make_parent(const char *dest, const char *rel) {
    char dir[PLAT_PATH_MAX * 2];
    const char *slash = strrchr(rel, '/');
    if (!slash) return 1;
    int n = snprintf(dir, sizeof dir, "%s/%.*s", dest, (int)(slash - rel), rel);
    if (n <= 0 || (size_t)n >= sizeof dir) return 0;
    plat_file_mkdir_p(dir);
    return plat_dir_exists(dir);
}

int gb_zip_extract_romfs(const GbZip *z, const GbZipRoot *r, const char *dest, GbZipFileFn on_file,
                         GbZipProgressFn progress, void *ctx, const volatile int *cancel, char *why, size_t why_cap) {
    // the files to unpack, checked for case collisions first
    const char **rels = malloc((z->n ? z->n : 1) * sizeof *rels);
    uint32_t *idx = malloc((z->n ? z->n : 1) * sizeof *idx);
    uint8_t *cbuf = NULL;
    PlatAppend *out = NULL;
    int rc = GB_ZIP_ERR_IO;
    if (!rels || !idx) {
        set_why(why, why_cap, "%s", "out of memory");
        goto done;
    }
    uint32_t m = 0;
    uint64_t total = 0, done_bytes = 0;
    for (uint32_t i = 0; i < z->n; i++) {
        const char *rel = romfs_rel(&z->e[i], r);
        if (!rel) continue;
        rels[m] = rel, idx[m++] = i;
        total += z->e[i].usize;
    }
    if (!m) {
        rc = GB_ZIP_ERR_LAYOUT;
        set_why(why, why_cap, "%s", "no RomFS files");
        goto done;
    }
    {
        const char **sorted = malloc(m * sizeof *sorted);
        if (!sorted) {
            set_why(why, why_cap, "%s", "out of memory");
            goto done;
        }
        memcpy(sorted, rels, m * sizeof *sorted);
        qsort(sorted, m, sizeof *sorted, cmp_ci);
        for (uint32_t i = 1; i < m; i++)
            if (!cmp_ci(&sorted[i - 1], &sorted[i])) {
                rc = GB_ZIP_ERR_UNSAFE;
                set_why(why, why_cap, "two files named %s (letter case aside)", sorted[i]);
                free(sorted);
                goto done;
            }
        free(sorted);
    }
    enum { CHUNK = 1u << 20 };
    for (uint32_t k = 0; k < m; k++) {
        if (cancel && *cancel) {
            rc = GB_ZIP_ERR_CANCEL;
            set_why(why, why_cap, "%s", "cancelled");
            goto done;
        }
        const GbZipEntry *e = &z->e[idx[k]];
        const char *rel = rels[k];
        if (e->method != 0 && e->method != 8) {
            rc = GB_ZIP_ERR_METHOD;
            set_why(why, why_cap, "%s uses a compression other than deflate", rel);
            goto done;
        }
        uint8_t lh[30];
        if (!read_at(z, lh, 30, e->local) || rd32(lh) != 0x04034b50) {
            rc = GB_ZIP_ERR_FORMAT;
            set_why(why, why_cap, "a damaged entry %s", rel);
            goto done;
        }
        uint64_t data = e->local + 30 + rd16(lh + 26) + rd16(lh + 28);
        if (data > z->size || e->csize > z->size - data) {
            rc = GB_ZIP_ERR_FORMAT;
            set_why(why, why_cap, "an entry outside the file: %s", rel);
            goto done;
        }
        if (e->method == 0 && e->csize != e->usize) {
            rc = GB_ZIP_ERR_FORMAT;
            set_why(why, why_cap, "a stored entry with two sizes: %s", rel);
            goto done;
        }
        if (e->method == 8 && (e->usize > GB_ZIP_MAX_ENTRY || e->csize > GB_ZIP_MAX_ENTRY)) {
            rc = GB_ZIP_ERR_BIG;
            set_why(why, why_cap, "%s is over 512 MiB compressed", rel);
            goto done;
        }
        char path[PLAT_PATH_MAX * 2];
        int pn = snprintf(path, sizeof path, "%s/%s", dest, rel);
        if (pn <= 0 || (size_t)pn >= sizeof path || !make_parent(dest, rel) || !(out = plat_append_open(path))) {
            set_why(why, why_cap, "cannot write %s", rel);
            goto done;
        }
        Sha256 sha;
        sha256_init(&sha);
        uint32_t crc = 0;
        if (e->method == 0) {
            if (!cbuf && !(cbuf = malloc(CHUNK))) {
                set_why(why, why_cap, "%s", "out of memory");
                goto done;
            }
            for (uint64_t off = 0; off < e->usize;) {
                if (cancel && *cancel) {
                    rc = GB_ZIP_ERR_CANCEL;
                    set_why(why, why_cap, "%s", "cancelled");
                    goto done;
                }
                uint32_t want = e->usize - off > CHUNK ? CHUNK : (uint32_t)(e->usize - off);
                if (!read_at(z, cbuf, want, data + off)) {
                    set_why(why, why_cap, "cannot read %s", rel);
                    goto done;
                }
                if (!plat_append_write(out, cbuf, want)) {
                    set_why(why, why_cap, "cannot write %s", rel);
                    goto done;
                }
                crc = gb_crc32(crc, cbuf, want);
                sha256_update(&sha, cbuf, want);
                off += want, done_bytes += want;
                if (progress) progress(ctx, done_bytes, total);
            }
        } else {
            uint8_t *in = malloc(e->csize ? (size_t)e->csize : 1), *ob = malloc(e->usize ? (size_t)e->usize : 1);
            if (!in || !ob) {
                free(in);
                free(ob);
                set_why(why, why_cap, "%s", "out of memory");
                goto done;
            }
            int ok = e->csize <= UINT32_MAX && read_at(z, in, (uint32_t)e->csize, data);
            int got = ok ? stbi_zlib_decode_noheader_buffer((char *)ob, (int)e->usize, (const char *)in, (int)e->csize)
                         : -1;
            free(in);
            if (got < 0 || (uint64_t)got != e->usize) {
                free(ob);
                rc = ok ? GB_ZIP_ERR_FORMAT : GB_ZIP_ERR_IO;
                set_why(why, why_cap, ok ? "%s does not inflate to its size" : "cannot read %s", rel);
                goto done;
            }
            crc = gb_crc32(0, ob, (size_t)e->usize);
            sha256_update(&sha, ob, (size_t)e->usize);
            ok = plat_append_write(out, ob, (size_t)e->usize);
            free(ob);
            if (!ok) {
                set_why(why, why_cap, "cannot write %s", rel);
                goto done;
            }
            done_bytes += e->usize;
            if (progress) progress(ctx, done_bytes, total);
        }
        int closed = plat_append_close(out);
        out = NULL;
        if (!closed) {
            set_why(why, why_cap, "cannot write %s", rel);
            goto done;
        }
        if (crc != e->crc) {
            rc = GB_ZIP_ERR_FORMAT;
            set_why(why, why_cap, "%s fails its CRC", rel);
            goto done;
        }
        uint8_t d[32];
        char hex[65];
        sha256_final(&sha, d);
        hex32(d, hex);
        if (on_file && !on_file(ctx, rel, e->usize, hex)) {
            rc = GB_ZIP_ERR_CANCEL;
            set_why(why, why_cap, "%s", "stopped");
            goto done;
        }
    }
    rc = GB_ZIP_OK;
done:
    if (out) plat_append_close(out);
    free(cbuf);
    free(rels);
    free(idx);
    return rc;
}
