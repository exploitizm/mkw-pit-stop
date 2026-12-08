// A player's saves as zips in <game>/backups: made, listed, checked, deleted, and one restored at the next start
// (save_backup.h says what and why). The zip code is this file's own (stored entries, CRC-32, no zip64), the format
// of PKWARE's APPNOTE.TXT 6.3.10 sections 4.3.7 (local header), 4.3.12 (central directory) and 4.3.16 (end record);
// inflate is stb_image's zlib decoder (runtime/third_party/stb, MIT or public domain), compiled here with its functions
// static as gamebanana/gb_zip.c does, so it cannot clash with the other copies.
#include "save_backup.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/platform.h"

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

void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#define PATH_CAP PLAT_PATH_MAX            // what the platform layer takes (posix_path's buffer)
#define ENTRY_NAME_MAX 512                // an archive name; a save's deepest is ~60 bytes
#define CD_MAX (64u << 20)                // a central directory over this is not a save's
#define PHASE_B_MARKER ".mkw-restore-phase-b"

#define SIG_LOCAL 0x04034b50u
#define SIG_CENTRAL 0x02014b50u
#define SIG_END 0x06054b50u
#define SIG_END64_LOC 0x07064b50u

static void say(char *why, size_t cap, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void say(char *why, size_t cap, const char *fmt, ...) {
    if (!why || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

const char *save_backup_error(int code) {
    switch (code) {
    case SB_OK: return "ok";
    case SB_ERR_IO: return "a file could not be read or written";
    case SB_ERR_FORMAT: return "not a zip, or a damaged one";
    case SB_ERR_UNSAFE: return "an entry that could write outside the save folder";
    case SB_ERR_BIG: return "too big for a save backup";
    case SB_ERR_METHOD: return "encrypted, or compressed in a way not supported";
    case SB_ERR_NAME: return "not a backup's name";
    case SB_ERR_MISSING: return "the backup is not there";
    case SB_ERR_NOPROFILE: return "the player's save folder is not there";
    case SB_ERR_BUSY: return "a save is being written";
    case SB_ERR_STAGED: return "the backup is staged for restore";
    }
    return "unknown error";
}

// ---- CRC-32 (ISO-HDLC, zip's), four bits at a time: a save is a few MiB and this runs off the game's threads
static const uint32_t CRC_NIBBLE[16] = {
    0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu, 0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
    0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu, 0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu,
};
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ CRC_NIBBLE[crc & 15];
        crc = (crc >> 4) ^ CRC_NIBBLE[crc & 15];
    }
    return ~crc;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v), wr16(p + 2, v >> 16); }

static int join(char *out, size_t cap, const char *a, const char *b) {
    int n = b && *b ? snprintf(out, cap, "%s/%s", a, b) : snprintf(out, cap, "%s", a);
    return n > 0 && (size_t)n < cap;
}

static int is_digits(const char *s) {
    if (!*s) return 0;
    for (; *s; s++)
        if (*s < '0' || *s > '9') return 0;
    return 1;
}

static int ends_with_zip(const char *s) {
    size_t n = strlen(s);
    if (n < 4) return 0;
    const char *e = s + n - 4;
    return e[0] == '.' && (e[1] | 32) == 'z' && (e[2] | 32) == 'i' && (e[3] | 32) == 'p';
}

// ---- names
int save_backup_name_ok(const char *name) {
    if (!name || !*name || name[0] == '.' || strlen(name) >= SAVE_BACKUP_NAME_MAX || !ends_with_zip(name) ||
        strlen(name) == 4)
        return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || *p == 0x7f || strchr("/\\:<>\"|?*", *p)) return 0;
    return 1;
}

int save_backup_entry_safe(const char *name) {
    size_t n = name ? strlen(name) : 0;
    if (!n || n >= ENTRY_NAME_MAX || name[0] == '/') return 0;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 0x20 || *p == 0x7f || strchr("\\:<>\"|?*", *p)) return 0;
    // every part between slashes: not empty, ".", or ".." (a directory entry's one trailing slash aside)
    const char *s = name, *end = name + n;
    if (end[-1] == '/') end--;
    if (end == name) return 0;
    while (s < end) {
        const char *slash = memchr(s, '/', (size_t)(end - s));
        const char *e = slash ? slash : end;
        size_t len = (size_t)(e - s);
        if (!len || (len == 1 && s[0] == '.') || (len == 2 && s[0] == '.' && s[1] == '.')) return 0;
        s = e + 1;
    }
    return 1;
}

// The parts of the player's folder a backup leaves out, and restore leaves alone: rel is a path under the folder.
static int top_is(const char *rel, const char *top) {
    size_t n = strlen(top);
    return !strncmp(rel, top, n) && (rel[n] == 0 || rel[n] == '/');
}
static int kept_on_restore(const char *rel) { return top_is(rel, "players") || top_is(rel, "instance.lock"); }
static int left_out(const char *rel) {
    return kept_on_restore(rel) || top_is(rel, "temp") || top_is(rel, "save-tx/work") ||
           !strncmp(rel, PHASE_B_MARKER, sizeof PHASE_B_MARKER);
}

// saves.py's cleaning of the player's name, re.sub(r"[^\w.-]+", "_", name).strip("._") or "player": letters, digits,
// "_", "." and "-" stay (UTF-8 sequences too, as \w keeps the letters of every script), each run of others is one "_".
static void clean_label(const char *label, char *out, size_t cap) {
    size_t n = 0;
    int run = 0;
    for (const unsigned char *p = (const unsigned char *)(label ? label : ""); *p && n + 2 < cap && n < 48; p++) {
        int keep = (*p >= '0' && *p <= '9') || ((*p | 32) >= 'a' && (*p | 32) <= 'z') || *p == '_' || *p == '.' ||
                   *p == '-' || *p >= 0x80;
        if (keep) out[n++] = (char)*p, run = 0;
        else if (!run) out[n++] = '_', run = 1;
    }
    // the length cap may have cut a UTF-8 sequence: its start dropped with it
    size_t k = n;
    while (k && ((unsigned char)out[k - 1] & 0xc0) == 0x80) k--;
    if (k && (unsigned char)out[k - 1] >= 0xc0) {
        unsigned char lead = (unsigned char)out[k - 1];
        size_t want = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : 2;
        if (n - (k - 1) < want) n = k - 1;
    }
    out[n] = 0;
    size_t a = 0;
    while (out[a] == '.' || out[a] == '_') a++;
    while (n > a && (out[n - 1] == '.' || out[n - 1] == '_')) n--;
    memmove(out, out + a, n - a);
    out[n - a] = 0;
    if (!out[0]) snprintf(out, cap, "player");
}

// "...-YYYYMMDD-HHMMSS[-n].zip": the time as a number and as text.
static int64_t name_stamp(const char *name, char *date, size_t cap) {
    size_t n = strlen(name);
    if (date && cap) date[0] = 0;
    if (n < 4) return 0;
    for (size_t i = 0; i + 16 <= n - 4; i++) {
        const char *p = name + i;
        if (p[0] != '-' || p[9] != '-') continue;
        int ok = 1;
        for (int k = 1; k < 16 && ok; k++)
            if (k != 9) ok = p[k] >= '0' && p[k] <= '9';
        const char *after = p + 16;
        if (!ok || !(after == name + n - 4 || *after == '-')) continue;
        int64_t v = 0;
        for (int k = 1; k < 16; k++)
            if (k != 9) v = v * 10 + (p[k] - '0');
        if (date) snprintf(date, cap, "%.4s-%.2s-%.2s %.2s:%.2s:%.2s", p + 1, p + 5, p + 7, p + 10, p + 12, p + 14);
        return v;
    }
    return 0;
}

// ---- reading a zip
typedef struct {
    char name[ENTRY_NAME_MAX];
    uint32_t crc, csize, usize, local;
    uint16_t method;
    int dir;
} Entry;

typedef struct {
    PlatFile *f;
    uint64_t size, cd_off, cd_size;
    uint32_t n;
    Entry *e;
} Zip;

static int read_at(PlatFile *f, uint64_t fsize, void *buf, uint64_t n, uint64_t off) {
    if (off > fsize || n > fsize - off) return 0;
    uint8_t *p = buf;
    while (n) {
        uint32_t want = n > (1u << 30) ? (1u << 30) : (uint32_t)n;
        int64_t got = plat_file_pread(f, p, want, off);
        if (got <= 0) return 0;
        p += got, off += (uint64_t)got, n -= (uint64_t)got;
    }
    return 1;
}

static void zip_close(Zip *z) {
    if (z->f) plat_file_close(z->f);
    free(z->e);
    memset(z, 0, sizeof *z);
}

static int fold(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int name_cmp_fold(const void *a, const void *b) {
    const char *x = (*(const Entry *const *)a)->name, *y = (*(const Entry *const *)b)->name;
    for (;; x++, y++) {
        int cx = fold((unsigned char)*x), cy = fold((unsigned char)*y);
        if (cx == '/' && !x[1]) cx = 0;   // "a/" (a directory entry) and "a" are one name
        if (cy == '/' && !y[1]) cy = 0;
        if (cx != cy || !cx) return cx - cy;
    }
}

// The end record and the central directory, every entry's name, flags and method checked. No entry's data is read.
static int zip_open(Zip *z, const char *path, char *why, size_t cap) {
    memset(z, 0, sizeof *z);
    int64_t size = plat_file_size(path);
    if (size < 0 || !(z->f = plat_file_open(path))) {
        say(why, cap, "cannot open %s", path);
        return plat_file_exists(path) ? SB_ERR_IO : SB_ERR_MISSING;
    }
    z->size = (uint64_t)size;
    if (z->size > SAVE_BACKUP_MAX_BYTES + CD_MAX) return say(why, cap, "%llu bytes", (unsigned long long)z->size), SB_ERR_BIG;
    if (z->size < 22) return say(why, cap, "no end record"), SB_ERR_FORMAT;
    // the end record: in the last 22 + 65535 bytes, the last signature whose comment reaches the end of the file
    uint32_t tail = z->size < 22 + 65535 ? (uint32_t)z->size : 22 + 65535;
    uint8_t *t = malloc(tail);
    if (!t || !read_at(z->f, z->size, t, tail, z->size - tail)) {
        free(t);
        return say(why, cap, "read failed"), SB_ERR_IO;
    }
    int64_t at = -1;
    for (int64_t i = (int64_t)tail - 22; i >= 0; i--)
        if (rd32(t + i) == SIG_END && (uint64_t)i + 22 + rd16(t + i + 20) == tail) {
            at = i;
            break;
        }
    if (at < 0) {
        free(t);
        return say(why, cap, "no end record"), SB_ERR_FORMAT;
    }
    const uint8_t *e = t + at;
    uint64_t end_off = z->size - tail + (uint64_t)at;
    uint16_t disk = rd16(e + 4), cd_disk = rd16(e + 6), here = rd16(e + 8), total = rd16(e + 10);
    z->cd_size = rd32(e + 12), z->cd_off = rd32(e + 16);
    int zip64 = total == 0xffff || z->cd_size == 0xffffffffu || z->cd_off == 0xffffffffu ||
                (at >= 20 && rd32(t + at - 20) == SIG_END64_LOC);
    free(t);
    if (zip64) return say(why, cap, "zip64"), SB_ERR_BIG;
    if (disk || cd_disk || here != total) return say(why, cap, "a multi-part archive"), SB_ERR_FORMAT;
    if (z->cd_off + z->cd_size > end_off) return say(why, cap, "central directory out of the file"), SB_ERR_FORMAT;
    if (z->cd_size > CD_MAX || total > SAVE_BACKUP_MAX_FILES) return say(why, cap, "%u entries", total), SB_ERR_BIG;
    z->n = total;
    uint8_t *cd = malloc(z->cd_size ? z->cd_size : 1);
    z->e = calloc(total ? total : 1, sizeof *z->e);
    if (!cd || !z->e || !read_at(z->f, z->size, cd, z->cd_size, z->cd_off)) {
        free(cd);
        return say(why, cap, "read failed"), SB_ERR_IO;
    }
    uint64_t pos = 0, sum = 0;
    int rc = SB_OK;
    for (uint32_t i = 0; i < total && rc == SB_OK; i++) {
        Entry *en = &z->e[i];
        if (pos + 46 > z->cd_size || rd32(cd + pos) != SIG_CENTRAL) {
            rc = SB_ERR_FORMAT, say(why, cap, "central directory entry %u", i);
            break;
        }
        const uint8_t *h = cd + pos;
        uint16_t made_by = rd16(h + 4), flags = rd16(h + 8);
        uint16_t nlen = rd16(h + 28), xlen = rd16(h + 30), clen = rd16(h + 32);
        uint32_t ext = rd32(h + 38);
        en->method = rd16(h + 10);
        en->crc = rd32(h + 16), en->csize = rd32(h + 20), en->usize = rd32(h + 24), en->local = rd32(h + 42);
        if (pos + 46 + nlen + xlen + clen > z->cd_size) {
            rc = SB_ERR_FORMAT, say(why, cap, "central directory entry %u", i);
            break;
        }
        if (!nlen || nlen >= ENTRY_NAME_MAX) {
            rc = SB_ERR_UNSAFE, say(why, cap, "an entry name of %u bytes", nlen);
            break;
        }
        memcpy(en->name, h + 46, nlen);
        en->name[nlen] = 0;
        pos += 46u + nlen + xlen + clen;
        if (memchr(en->name, 0, nlen) || !save_backup_entry_safe(en->name)) {
            rc = SB_ERR_UNSAFE, say(why, cap, "unsafe entry name \"%s\"", en->name);
            break;
        }
        unsigned host = made_by >> 8, mode = ext >> 16;
        if (host == 3 && (mode & 0170000u) == 0120000u) {   // Unix: a symbolic link
            rc = SB_ERR_UNSAFE, say(why, cap, "\"%s\" is a link", en->name);
            break;
        }
        en->dir = en->name[nlen - 1] == '/' || (host == 3 && (mode & 0170000u) == 0040000u) || (ext & 0x10);
        if (flags & 0x41) {   // bit 0 encrypted, bit 6 strong encryption
            rc = SB_ERR_METHOD, say(why, cap, "\"%s\" is encrypted", en->name);
            break;
        }
        if (en->method != 0 && en->method != 8) {
            rc = SB_ERR_METHOD, say(why, cap, "\"%s\" method %u", en->name, en->method);
            break;
        }
        if (en->dir && (en->usize || en->csize)) {
            rc = SB_ERR_FORMAT, say(why, cap, "directory \"%s\" with data", en->name);
            break;
        }
        if (en->usize == 0xffffffffu || en->csize == 0xffffffffu || en->local == 0xffffffffu) {
            rc = SB_ERR_BIG, say(why, cap, "zip64 entry \"%s\"", en->name);
            break;
        }
        if (en->usize > SAVE_BACKUP_MAX_ENTRY || (sum += en->usize) > SAVE_BACKUP_MAX_BYTES) {
            rc = SB_ERR_BIG, say(why, cap, "\"%s\" unpacks to %u bytes", en->name, en->usize);
            break;
        }
        if (en->method == 0 && en->csize != en->usize) {
            rc = SB_ERR_FORMAT, say(why, cap, "\"%s\" stored with two sizes", en->name);
            break;
        }
        if ((uint64_t)en->local + 30 + en->csize > z->cd_off) {
            rc = SB_ERR_FORMAT, say(why, cap, "\"%s\" out of the file", en->name);
            break;
        }
    }
    free(cd);
    if (rc != SB_OK) return rc;
    // two names one case-insensitive file system holds as one (and a file and a directory of one name)
    Entry **order = malloc(sizeof *order * (total ? total : 1));
    if (!order) return say(why, cap, "out of memory"), SB_ERR_IO;
    for (uint32_t i = 0; i < total; i++) order[i] = &z->e[i];
    if (total) qsort(order, total, sizeof *order, name_cmp_fold);
    for (uint32_t i = 1; i < total && rc == SB_OK; i++)
        if (!name_cmp_fold(&order[i - 1], &order[i]))
            rc = SB_ERR_UNSAFE, say(why, cap, "\"%s\" twice", order[i]->name);
    free(order);
    return rc;
}

// Entry i's bytes, unpacked and checked against its CRC-32 and size, into a malloc'd buffer.
static int zip_read(Zip *z, uint32_t i, uint8_t **out, char *why, size_t cap) {
    *out = NULL;
    const Entry *en = &z->e[i];
    uint8_t lh[30];
    if (!read_at(z->f, z->size, lh, 30, en->local) || rd32(lh) != SIG_LOCAL)
        return say(why, cap, "\"%s\": no local header", en->name), SB_ERR_FORMAT;
    uint16_t nlen = rd16(lh + 26), xlen = rd16(lh + 28);
    if (rd16(lh + 8) != en->method || (rd16(lh + 6) & 0x41))
        return say(why, cap, "\"%s\": local header differs", en->name), SB_ERR_FORMAT;
    char lname[ENTRY_NAME_MAX];
    if (nlen != strlen(en->name) || !read_at(z->f, z->size, lname, nlen, en->local + 30u) ||
        memcmp(lname, en->name, nlen))
        return say(why, cap, "\"%s\": local name differs", en->name), SB_ERR_FORMAT;
    uint64_t data = (uint64_t)en->local + 30 + nlen + xlen;
    if (data + en->csize > z->cd_off) return say(why, cap, "\"%s\" out of the file", en->name), SB_ERR_FORMAT;
    uint8_t *in = malloc(en->csize ? en->csize : 1);
    if (!in) return say(why, cap, "out of memory"), SB_ERR_IO;
    if (!read_at(z->f, z->size, in, en->csize, data)) {
        free(in);
        return say(why, cap, "\"%s\": read failed", en->name), SB_ERR_IO;
    }
    uint8_t *buf = in;
    if (en->method == 8) {
        buf = malloc(en->usize ? en->usize : 1);
        int got = buf ? stbi_zlib_decode_noheader_buffer((char *)buf, (int)(en->usize ? en->usize : 1),
                                                         (const char *)in, (int)en->csize)
                      : -1;
        free(in);
        if (got < 0 || (uint32_t)got != en->usize) {
            free(buf);
            return say(why, cap, "\"%s\": damaged data", en->name), SB_ERR_FORMAT;
        }
    }
    if (crc32_update(0, buf, en->usize) != en->crc) {
        free(buf);
        return say(why, cap, "\"%s\": CRC mismatch", en->name), SB_ERR_FORMAT;
    }
    *out = buf;
    return SB_OK;
}

// Opens and checks the whole archive; every entry's bytes go to cb when it is not NULL (after the whole archive was
// checked once, so cb never sees a part of a damaged one).
typedef int (*EntryFn)(const Entry *e, const uint8_t *data, void *ctx);
static int zip_check(const char *path, EntryFn cb, void *ctx, uint32_t *files, uint64_t *bytes, char *why,
                     size_t cap) {
    Zip z;
    int rc = zip_open(&z, path, why, cap);
    uint32_t nf = 0;
    uint64_t nb = 0;
    for (int pass = 0; pass < (cb ? 2 : 1) && rc == SB_OK; pass++)
        for (uint32_t i = 0; i < z.n && rc == SB_OK; i++) {
            if (z.e[i].dir) {
                if (pass == 1) rc = cb(&z.e[i], NULL, ctx);
                continue;
            }
            uint8_t *data;
            rc = zip_read(&z, i, &data, why, cap);
            if (rc == SB_OK && pass == 0) nf++, nb += z.e[i].usize;
            if (rc == SB_OK && pass == 1) {
                rc = cb(&z.e[i], data, ctx);
                if (rc != SB_OK) say(why, cap, "\"%s\": %s", z.e[i].name, save_backup_error(rc));
            }
            free(data);
        }
    zip_close(&z);
    if (files) *files = nf;
    if (bytes) *bytes = nb;
    return rc;
}

// ---- files
static int read_whole(const char *path, uint8_t **out, uint64_t *n) {
    *out = NULL;
    int64_t size = plat_file_size(path);
    if (size < 0) return plat_fs_kind(path) == PLAT_FS_MISSING ? SB_ERR_MISSING : SB_ERR_IO;
    if ((uint64_t)size > SAVE_BACKUP_MAX_ENTRY) return SB_ERR_BIG;
    PlatFile *f = plat_file_open(path);
    if (!f) return plat_fs_kind(path) == PLAT_FS_MISSING ? SB_ERR_MISSING : SB_ERR_IO;
    uint8_t *buf = malloc(size ? (size_t)size : 1);
    int ok = buf && read_at(f, (uint64_t)size, buf, (uint64_t)size, 0);
    // a file that grew meanwhile: the caller's quiet() check throws the backup away
    plat_file_close(f);
    if (!ok) {
        free(buf);
        return SB_ERR_IO;
    }
    *out = buf, *n = (uint64_t)size;
    return SB_OK;
}

static int write_all(PlatFile *f, const void *data, uint64_t n, uint64_t off) {
    const uint8_t *p = data;
    while (n) {
        uint32_t want = n > (1u << 30) ? (1u << 30) : (uint32_t)n;
        int64_t put = plat_file_pwrite(f, p, want, off);
        if (put <= 0) return 0;
        p += put, off += (uint64_t)put, n -= (uint64_t)put;
    }
    return 1;
}

// A new file holding data, on the disk at return; 0 when anything failed (the file is then removed).
static int write_new(const char *path, const uint8_t *data, uint64_t n) {
    PlatFile *f = plat_fs_create(path, NULL);
    if (!f) return 0;
    int ok = write_all(f, data, n, 0) && plat_file_fsync(f);
    plat_file_close(f);
    if (!ok) plat_fs_unlink(path);
    return ok;
}

// Everything under path (path too); links are removed, never followed.
static int remove_tree(const char *path);
static int remove_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    const char *dir = ctx;
    char p[PATH_CAP];
    if (!join(p, sizeof p, dir, name)) return 0;
    if (kind == PLAT_FS_DIR) return remove_tree(p);
    return plat_fs_unlink(p) == PLAT_FS_OK;
}
static int remove_tree(const char *path) {
    int kind = plat_fs_kind(path);
    if (kind == PLAT_FS_MISSING) return 1;
    if (kind != PLAT_FS_DIR) return plat_fs_unlink(path) == PLAT_FS_OK;
    if (plat_fs_list(path, remove_cb, (void *)path) != PLAT_FS_OK) return 0;
    return plat_fs_rmdir(path) == PLAT_FS_OK;
}

// ---- walking the player's folder
typedef struct {
    char **rel;
    uint32_t n, cap;
    int failed;
} Walk;

static int walk_dir(const char *root, const char *rel, Walk *w);
typedef struct {
    const char *root, *rel;
    Walk *w;
} WalkCtx;
static int walk_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    WalkCtx *c = ctx;
    char sub[ENTRY_NAME_MAX];
    int fits = *c->rel ? join(sub, sizeof sub, c->rel, name) : snprintf(sub, sizeof sub, "%s", name) < (int)sizeof sub;
    if (!fits || !save_backup_entry_safe(sub)) {
        c->w->failed = SB_ERR_UNSAFE;   // a name the archive could not hold back the same way
        return 0;
    }
    if (left_out(sub) || kind == PLAT_FS_LINK) return 1;
    if (kind == PLAT_FS_DIR) return walk_dir(c->root, sub, c->w);
    if (c->w->n == c->w->cap) {
        uint32_t cap = c->w->cap ? c->w->cap * 2 : 64;
        char **r = realloc(c->w->rel, sizeof *r * cap);
        if (!r) return c->w->failed = SB_ERR_IO, 0;
        c->w->rel = r, c->w->cap = cap;
    }
    if (c->w->n >= SAVE_BACKUP_MAX_FILES) return c->w->failed = SB_ERR_BIG, 0;
    if (!(c->w->rel[c->w->n] = strdup(sub))) return c->w->failed = SB_ERR_IO, 0;
    c->w->n++;
    return 1;
}
static int walk_dir(const char *root, const char *rel, Walk *w) {
    char dir[PATH_CAP];
    if (!join(dir, sizeof dir, root, rel)) return w->failed = SB_ERR_IO, 0;
    WalkCtx c = {root, rel, w};
    if (plat_fs_list(dir, walk_cb, &c) != PLAT_FS_OK && !w->failed) w->failed = SB_ERR_IO;
    return !w->failed;
}
static int str_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }
static void walk_free(Walk *w) {
    for (uint32_t i = 0; i < w->n; i++) free(w->rel[i]);
    free(w->rel);
    memset(w, 0, sizeof *w);
}

// ---- writing a zip
typedef struct {
    uint8_t *cd;
    size_t cd_len, cd_cap;
    uint64_t off;
} ZipOut;

static int cd_add(ZipOut *o, const char *name, uint32_t crc, uint32_t size, uint32_t local, uint16_t dtime,
                  uint16_t ddate) {
    size_t nlen = strlen(name), need = 46 + nlen;
    if (o->cd_len + need > o->cd_cap) {
        size_t cap = o->cd_cap ? o->cd_cap * 2 : 4096;
        while (cap < o->cd_len + need) cap *= 2;
        uint8_t *p = realloc(o->cd, cap);
        if (!p) return 0;
        o->cd = p, o->cd_cap = cap;
    }
    uint8_t *h = o->cd + o->cd_len;
    memset(h, 0, 46);
    wr32(h, SIG_CENTRAL);
    wr16(h + 4, 3u << 8 | 20);   // made by Unix, zip 2.0
    wr16(h + 6, 20);
    wr16(h + 8, 0x800);          // names in UTF-8
    wr16(h + 12, dtime), wr16(h + 14, ddate);
    wr32(h + 16, crc), wr32(h + 20, size), wr32(h + 24, size);
    wr16(h + 28, (uint32_t)nlen);
    wr32(h + 38, 0100644u << 16);   // a regular file, rw-r--r--
    wr32(h + 42, local);
    memcpy(h + 46, name, nlen);
    o->cd_len += need;
    return 1;
}

// The zip of files (rel, under root) into a new file at path.
static int write_zip(const char *path, const char *root, const Walk *w, uint32_t *files, uint64_t *bytes,
                     SaveBackupQuietFn quiet, void *ctx, char *why, size_t cap) {
    int err = 0;
    PlatFile *f = plat_fs_create(path, &err);
    if (!f) return say(why, cap, "cannot create %s", path), err == PLAT_FS_EXISTS ? SB_ERR_NAME : SB_ERR_IO;
    struct tm tm;
    plat_local_time(&tm);
    uint16_t dtime = (uint16_t)(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2);
    uint16_t ddate = (uint16_t)((tm.tm_year > 80 ? tm.tm_year - 80 : 0) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    ZipOut o = {0};
    int rc = SB_OK;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < w->n && rc == SB_OK; i++) {
        if (quiet && i % 64 == 63 && !quiet(ctx)) {
            rc = SB_ERR_BUSY;
            break;
        }
        char full[PATH_CAP];
        uint8_t *data = NULL;
        uint64_t n = 0;
        if (!join(full, sizeof full, root, w->rel[i])) {
            rc = SB_ERR_IO;
            break;
        }
        rc = read_whole(full, &data, &n);
        if (rc == SB_ERR_MISSING) rc = quiet ? SB_ERR_BUSY : SB_ERR_IO;   // gone since the walk: the save changed
        if (rc != SB_OK) {
            say(why, cap, "cannot read %s", full);
            break;
        }
        if ((sum += n) > SAVE_BACKUP_MAX_BYTES || o.off + 30 + n > 0xfffffff0u) {
            free(data);
            rc = SB_ERR_BIG, say(why, cap, "the save is over %llu bytes", (unsigned long long)SAVE_BACKUP_MAX_BYTES);
            break;
        }
        uint32_t crc = crc32_update(0, data, (size_t)n);
        size_t nlen = strlen(w->rel[i]);
        uint8_t lh[30] = {0};
        wr32(lh, SIG_LOCAL);
        wr16(lh + 4, 20), wr16(lh + 6, 0x800);
        wr16(lh + 10, dtime), wr16(lh + 12, ddate);
        wr32(lh + 14, crc), wr32(lh + 18, (uint32_t)n), wr32(lh + 22, (uint32_t)n);
        wr16(lh + 26, (uint32_t)nlen);
        uint32_t local = (uint32_t)o.off;
        int ok = write_all(f, lh, 30, o.off) && write_all(f, w->rel[i], nlen, o.off + 30) &&
                 write_all(f, data, n, o.off + 30 + nlen) && cd_add(&o, w->rel[i], crc, (uint32_t)n, local, dtime,
                                                                    ddate);
        free(data);
        if (!ok) {
            rc = SB_ERR_IO, say(why, cap, "cannot write %s", path);
            break;
        }
        o.off += 30 + nlen + n;
    }
    if (rc == SB_OK) {
        uint8_t end[22] = {0};
        wr32(end, SIG_END);
        wr16(end + 8, w->n), wr16(end + 10, w->n);
        wr32(end + 12, (uint32_t)o.cd_len), wr32(end + 16, (uint32_t)o.off);
        if (o.off + o.cd_len + 22 > 0xffffffffu || !write_all(f, o.cd, o.cd_len, o.off) ||
            !write_all(f, end, 22, o.off + o.cd_len) || !plat_file_fsync(f))
            rc = SB_ERR_IO, say(why, cap, "cannot write %s", path);
    }
    free(o.cd);
    plat_file_close(f);
    if (rc != SB_OK) plat_fs_unlink(path);
    if (files) *files = w->n;
    if (bytes) *bytes = sum;
    return rc;
}

int save_backup_create(const char *profile_dir, const char *backups_dir, const char *label, SaveBackupQuietFn quiet,
                       void *ctx, char *name_out, size_t name_cap, uint32_t *files, uint64_t *bytes, char *why,
                       size_t why_cap) {
    if (name_out && name_cap) name_out[0] = 0;
    if (why && why_cap) why[0] = 0;
    if (plat_fs_kind(profile_dir) != PLAT_FS_DIR) return say(why, why_cap, "%s", profile_dir), SB_ERR_NOPROFILE;
    if (quiet && !quiet(ctx)) return SB_ERR_BUSY;
    plat_file_mkdir_p(backups_dir);
    if (plat_fs_kind(backups_dir) != PLAT_FS_DIR) return say(why, why_cap, "cannot make %s", backups_dir), SB_ERR_IO;
    Walk w = {0};
    walk_dir(profile_dir, "", &w);
    if (w.failed) {
        int rc = w.failed;
        walk_free(&w);
        return say(why, why_cap, "cannot list %s", profile_dir), rc;
    }
    if (w.n) qsort(w.rel, w.n, sizeof *w.rel, str_cmp);
    char stem[96];
    clean_label(label, stem, sizeof stem);
    struct tm tm;
    plat_local_time(&tm);
    size_t len = strlen(stem);
    snprintf(stem + len, sizeof stem - len, "-%04d%02d%02d-%02d%02d%02d", tm.tm_year + 1900, tm.tm_mon + 1,
             tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    // a free name: the zip and its partial both absent, the partial created exclusively
    char name[SAVE_BACKUP_NAME_MAX], zip[PATH_CAP], part[PATH_CAP];
    int rc = SB_ERR_NAME;
    for (int k = 0; k < 100 && rc == SB_ERR_NAME; k++) {
        if (k) snprintf(name, sizeof name, "%s-%d.zip", stem, k);
        else snprintf(name, sizeof name, "%s.zip", stem);
        if (!join(zip, sizeof zip, backups_dir, name) || (size_t)snprintf(part, sizeof part, "%s.part", zip) >= sizeof part) {
            rc = SB_ERR_IO;
            break;
        }
        if (plat_fs_kind(zip) != PLAT_FS_MISSING) continue;
        rc = write_zip(part, profile_dir, &w, files, bytes, quiet, ctx, why, why_cap);
    }
    walk_free(&w);
    if (rc != SB_OK) return rc;
    // read back whole (the same reader a restore uses), then asked again whether a save was written meanwhile
    uint32_t nf = 0;
    rc = zip_check(part, NULL, NULL, &nf, NULL, why, why_cap);
    if (rc == SB_OK && quiet && !quiet(ctx)) rc = SB_ERR_BUSY;
    if (rc == SB_OK) {
        int r = plat_fs_rename(part, zip, 1);
        for (int k = 1; r == PLAT_FS_EXISTS && k < 100; k++) {   // made by another process since the check
            snprintf(name, sizeof name, "%s-%d.zip", stem, k);
            if (!join(zip, sizeof zip, backups_dir, name)) break;
            r = plat_fs_rename(part, zip, 1);
        }
        if (r != PLAT_FS_OK) rc = SB_ERR_IO, say(why, why_cap, "cannot rename %s", part);
    }
    if (rc != SB_OK) {
        plat_fs_unlink(part);
        return rc;
    }
    plat_fs_sync_dir(backups_dir);
    if (name_out) snprintf(name_out, name_cap, "%s", name);
    return SB_OK;
}

// ---- the list
typedef struct {
    const char *dir;
    SaveBackupInfo *all;
    int n, cap;
} ListCtx;

static int list_cb(const char *name, int kind, uint64_t size, void *ctx) {
    ListCtx *c = ctx;
    if (kind != PLAT_FS_FILE || !save_backup_name_ok(name)) return 1;
    if (c->n == c->cap) {
        int cap = c->cap ? c->cap * 2 : 32;
        SaveBackupInfo *p = realloc(c->all, sizeof *p * (size_t)cap);
        if (!p) return 0;
        c->all = p, c->cap = cap;
    }
    SaveBackupInfo *b = &c->all[c->n++];
    memset(b, 0, sizeof *b);
    snprintf(b->name, sizeof b->name, "%s", name);
    b->stamp = name_stamp(name, b->date, sizeof b->date);
    b->size = size;
    b->automatic = !strncmp(name, SAVE_BACKUP_AUTO_LABEL "-", sizeof SAVE_BACKUP_AUTO_LABEL);
    return 1;
}

static int info_cmp(const void *a, const void *b) {
    const SaveBackupInfo *x = a, *y = b;
    if (x->stamp != y->stamp) return x->stamp < y->stamp ? 1 : -1;
    return -strcmp(x->name, y->name);
}

int save_backup_list(const char *backups_dir, SaveBackupInfo *out, int max, int *total, uint64_t *total_bytes) {
    ListCtx c = {backups_dir, NULL, 0, 0};
    if (total) *total = 0;
    if (total_bytes) *total_bytes = 0;
    if (plat_fs_kind(backups_dir) != PLAT_FS_DIR) return 0;
    plat_fs_list(backups_dir, list_cb, &c);
    if (c.n) qsort(c.all, (size_t)c.n, sizeof *c.all, info_cmp);
    uint64_t sum = 0;
    int shown = 0;
    for (int i = 0; i < c.n; i++) {
        char path[PATH_CAP];
        if (!join(path, sizeof path, backups_dir, c.all[i].name)) continue;
        if (c.all[i].size == PLAT_FS_SIZE_UNKNOWN || !c.all[i].size) {
            int64_t s = plat_file_size(path);
            c.all[i].size = s > 0 ? (uint64_t)s : 0;
        }
        sum += c.all[i].size;
        if (shown >= max) continue;
        Zip z;
        if (zip_open(&z, path, NULL, 0) == SB_OK) {
            c.all[i].readable = 1;
            for (uint32_t k = 0; k < z.n; k++) c.all[i].files += !z.e[k].dir;
        }
        zip_close(&z);
        out[shown++] = c.all[i];
    }
    if (total) *total = c.n;
    if (total_bytes) *total_bytes = sum;
    free(c.all);
    return shown;
}

int save_backup_verify(const char *backups_dir, const char *name, uint32_t *files, uint64_t *bytes, char *why,
                       size_t why_cap) {
    if (files) *files = 0;
    if (bytes) *bytes = 0;
    if (!save_backup_name_ok(name)) return say(why, why_cap, "\"%s\"", name ? name : ""), SB_ERR_NAME;
    char path[PATH_CAP];
    if (!join(path, sizeof path, backups_dir, name)) return SB_ERR_NAME;
    if (plat_fs_kind(path) != PLAT_FS_FILE) return say(why, why_cap, "%s", name), SB_ERR_MISSING;
    return zip_check(path, NULL, NULL, files, bytes, why, why_cap);
}

// ---- staging
static int marker_path(const char *backups_dir, const char *file, char *out, size_t cap) {
    return join(out, cap, backups_dir, file);
}

int save_backup_pending(const char *backups_dir, char *name, size_t name_cap, char *player_id, size_t id_cap) {
    char path[PATH_CAP];
    if (name && name_cap) name[0] = 0;
    if (player_id && id_cap) player_id[0] = 0;
    if (!marker_path(backups_dir, SAVE_BACKUP_PENDING, path, sizeof path)) return 0;
    uint64_t n = 0;
    char *text = (char *)plat_file_read(path, &n);   // NUL-terminated
    if (!text) return 0;
    char *nl = strchr(text, '\n');
    char *id = nl ? nl + 1 : (char *)"";
    if (nl) *nl = 0;
    id[strcspn(id, "\r\n")] = 0;
    int ok = save_backup_name_ok(text) && (!*id || (is_digits(id) && strlen(id) < 12));
    if (ok) {
        if (name) snprintf(name, name_cap, "%s", text);
        if (player_id) snprintf(player_id, id_cap, "%s", id);
    }
    free(text);
    return ok;
}

int save_backup_stage_restore(const char *backups_dir, const char *name, const char *player_id, char *why,
                              size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!player_id) player_id = "";
    if (*player_id && (!is_digits(player_id) || strlen(player_id) >= 12))
        return say(why, why_cap, "player \"%s\"", player_id), SB_ERR_NAME;
    int rc = save_backup_verify(backups_dir, name, NULL, NULL, why, why_cap);
    if (rc != SB_OK) return rc;
    char path[PATH_CAP], text[SAVE_BACKUP_NAME_MAX + 24];
    int n = snprintf(text, sizeof text, "%s\n%s\n", name, player_id);
    if (!marker_path(backups_dir, SAVE_BACKUP_PENDING, path, sizeof path) || !plat_file_write_atomic(path, text, (size_t)n))
        return say(why, why_cap, "cannot write %s", SAVE_BACKUP_PENDING), SB_ERR_IO;
    return SB_OK;
}

int save_backup_cancel_restore(const char *backups_dir) {
    char path[PATH_CAP];
    if (!marker_path(backups_dir, SAVE_BACKUP_PENDING, path, sizeof path)) return SB_ERR_IO;
    int r = plat_fs_unlink(path);
    return r == PLAT_FS_OK || plat_fs_kind(path) == PLAT_FS_MISSING ? SB_OK : SB_ERR_IO;
}

int save_backup_last_result(const char *backups_dir, char *out, size_t cap) {
    char path[PATH_CAP];
    if (cap) out[0] = 0;
    if (!marker_path(backups_dir, SAVE_BACKUP_RESULT, path, sizeof path)) return 0;
    uint64_t n = 0;
    char *text = (char *)plat_file_read(path, &n);
    if (!text) return 0;
    text[strcspn(text, "\r\n")] = 0;
    snprintf(out, cap, "%s", text);
    free(text);
    return out[0] != 0;
}

void save_backup_clear_result(const char *backups_dir) {
    char path[PATH_CAP];
    if (marker_path(backups_dir, SAVE_BACKUP_RESULT, path, sizeof path)) plat_fs_unlink(path);
}

int save_backup_delete(const char *backups_dir, const char *name, char *why, size_t why_cap) {
    if (why && why_cap) why[0] = 0;
    if (!save_backup_name_ok(name)) return say(why, why_cap, "\"%s\"", name ? name : ""), SB_ERR_NAME;
    char staged[SAVE_BACKUP_NAME_MAX];
    if (save_backup_pending(backups_dir, staged, sizeof staged, NULL, 0) && !strcmp(staged, name))
        return SB_ERR_STAGED;
    char path[PATH_CAP];
    if (!join(path, sizeof path, backups_dir, name)) return SB_ERR_NAME;
    int kind = plat_fs_kind(path);
    if (kind == PLAT_FS_MISSING) return SB_ERR_MISSING;
    if (kind != PLAT_FS_FILE) return SB_ERR_NAME;   // never a directory or a link's target
    if (plat_fs_unlink(path) != PLAT_FS_OK) return say(why, why_cap, "cannot delete %s", name), SB_ERR_IO;
    plat_fs_sync_dir(backups_dir);
    return SB_OK;
}

// ---- restore at the start
static void result(const char *backups_dir, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void result(const char *backups_dir, const char *fmt, ...) {
    char line[600], path[PATH_CAP];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    rt_log("save backup: restore %s", line);
    size_t n = strlen(line);
    if (n + 1 < sizeof line) line[n++] = '\n', line[n] = 0;
    if (marker_path(backups_dir, SAVE_BACKUP_RESULT, path, sizeof path)) plat_file_write_atomic(path, line, n);
}

// Every directory of rel under root, the last part excluded.
static int make_parents(const char *root, const char *rel) {
    char p[PATH_CAP];
    if (!join(p, sizeof p, root, rel)) return 0;
    size_t skip = strlen(root) + 1;
    for (char *s = p + skip; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        int e = plat_fs_mkdir(p);
        int ok = e == PLAT_FS_OK || (e == PLAT_FS_EXISTS && plat_fs_kind(p) == PLAT_FS_DIR);
        *s = '/';
        if (!ok) return 0;
    }
    return 1;
}

// Unpacking into R: each file written, flushed, then read back against the entry's CRC-32.
static int unpack_cb(const Entry *e, const uint8_t *data, void *ctx) {
    const char *root = ctx;
    char rel[ENTRY_NAME_MAX];
    snprintf(rel, sizeof rel, "%s", e->name);
    size_t n = strlen(rel);
    if (n && rel[n - 1] == '/') rel[--n] = 0;
    if (kept_on_restore(rel) || left_out(rel)) return SB_OK;   // another player's folder, the lock: left alone
    char path[PATH_CAP];
    if (!make_parents(root, rel) || !join(path, sizeof path, root, rel)) return SB_ERR_IO;
    if (e->dir) {
        int r = plat_fs_mkdir(path);
        return r == PLAT_FS_OK || (r == PLAT_FS_EXISTS && plat_fs_kind(path) == PLAT_FS_DIR) ? SB_OK : SB_ERR_IO;
    }
    if (!write_new(path, data, e->usize)) return SB_ERR_IO;
    uint8_t *back = NULL;
    uint64_t got = 0;
    int rc = read_whole(path, &back, &got);
    if (rc == SB_OK && (got != e->usize || crc32_update(0, back, (size_t)got) != e->crc)) rc = SB_ERR_IO;
    free(back);
    return rc;
}

// Moving every entry of one directory into another (renames), except what a restore keeps in place.
typedef struct {
    const char *from, *to;
    int skip_kept;
    int failed;
    char failed_name[256];
} MoveCtx;
static int move_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)kind, (void)size;
    MoveCtx *m = ctx;
    if (m->skip_kept && (kept_on_restore(name) || !strcmp(name, PHASE_B_MARKER))) return 1;
    char a[PATH_CAP], b[PATH_CAP];
    if (!join(a, sizeof a, m->from, name) || !join(b, sizeof b, m->to, name) || plat_fs_rename(a, b, 0) != PLAT_FS_OK) {
        m->failed = 1;
        snprintf(m->failed_name, sizeof m->failed_name, "%s", name);
        return 0;
    }
    return 1;
}
// Renames are collected first: moving entries while the directory is being listed is not portable.
typedef struct {
    char (*names)[256];
    int n, cap;
} Names;
static int names_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)kind, (void)size;
    Names *l = ctx;
    if (strlen(name) >= 256) return 0;
    if (l->n == l->cap) {
        int cap = l->cap ? l->cap * 2 : 32;
        char (*p)[256] = realloc(l->names, sizeof *p * (size_t)cap);
        if (!p) return 0;
        l->names = p, l->cap = cap;
    }
    snprintf(l->names[l->n++], 256, "%s", name);
    return 1;
}
static int move_all(const char *from, const char *to, int skip_kept, char *why, size_t cap) {
    Names l = {0};
    if (plat_fs_list(from, names_cb, &l) != PLAT_FS_OK) {
        free(l.names);
        return say(why, cap, "cannot list %s", from), 0;
    }
    MoveCtx m = {from, to, skip_kept, 0, ""};
    for (int i = 0; i < l.n && !m.failed; i++) move_cb(l.names[i], 0, 0, &m);
    free(l.names);
    if (m.failed) say(why, cap, "cannot move %s/%s", from, m.failed_name);
    plat_fs_sync_dir(from);
    plat_fs_sync_dir(to);
    return !m.failed;
}

// The rest of a swap whose marker is written: R's entries into T, then O and R gone.
static int finish_swap(const char *t, const char *r, const char *o, char *why, size_t cap) {
    if (plat_fs_kind(r) == PLAT_FS_DIR && !move_all(r, t, 0, why, cap)) return 0;
    if (plat_fs_kind(r) == PLAT_FS_DIR) plat_fs_rmdir(r);
    char d[PATH_CAP];
    snprintf(d, sizeof d, "%s.discard", t);
    if (plat_fs_kind(d) != PLAT_FS_MISSING) remove_tree(d);
    if (plat_fs_rename(o, d, 1) != PLAT_FS_OK) remove_tree(o);   // the old entries' copy is in pre-restore-*.zip
    else remove_tree(d);
    return 1;
}

// Before the marker: T's entries back from O, and R and O removed. T is then as it was.
static int roll_back(const char *t, const char *r, const char *o, char *why, size_t cap) {
    int ok = 1;
    if (plat_fs_kind(o) == PLAT_FS_DIR) {
        ok = move_all(o, t, 0, why, cap);
        if (ok) plat_fs_rmdir(o);
    }
    remove_tree(r);
    return ok;
}

int save_backup_apply_pending(const char *profile_base, const char *backups_dir, int *restored, char *why,
                              size_t why_cap) {
    if (restored) *restored = 0;
    if (why && why_cap) why[0] = 0;
    char pending[PATH_CAP];
    if (!marker_path(backups_dir, SAVE_BACKUP_PENDING, pending, sizeof pending)) return SB_ERR_IO;
    if (plat_fs_kind(pending) == PLAT_FS_MISSING) return SB_OK;
    char name[SAVE_BACKUP_NAME_MAX], id[16];
    if (!save_backup_pending(backups_dir, name, sizeof name, id, sizeof id)) {
        plat_fs_unlink(pending);
        result(backups_dir, "failed: %s unreadable", SAVE_BACKUP_PENDING);
        return say(why, why_cap, "%s unreadable", SAVE_BACKUP_PENDING), SB_ERR_FORMAT;
    }
    char t[PATH_CAP], r[PATH_CAP], o[PATH_CAP], d[PATH_CAP], marker[PATH_CAP], zip[PATH_CAP];
    int fit = (*id ? snprintf(t, sizeof t, "%s/players/%s", profile_base, id) : snprintf(t, sizeof t, "%s", profile_base)) <
              (int)sizeof t - 16;
    if (!fit || !join(zip, sizeof zip, backups_dir, name)) {
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: path too long", name);
        return SB_ERR_IO;
    }
    for (size_t n = strlen(t); n > 1 && (t[n - 1] == '/' || t[n - 1] == '\\'); n--) t[n - 1] = 0;
    snprintf(r, sizeof r, "%s.restoring", t);
    snprintf(o, sizeof o, "%s.old", t);
    snprintf(d, sizeof d, "%s.discard", t);
    snprintf(marker, sizeof marker, "%s/%s", o, PHASE_B_MARKER);
    int rc = SB_OK;
    char msg[512] = "";

    // a start that stopped in the middle: finished (after the marker) or undone (before it)
    if (plat_fs_kind(d) == PLAT_FS_DIR && plat_fs_kind(o) == PLAT_FS_MISSING) {
        remove_tree(d);   // the swap was done; only the old copy's deletion stopped
        plat_fs_unlink(pending);
        result(backups_dir, "ok %s", name);
        if (restored) *restored = 1;
        return SB_OK;
    }
    if (plat_fs_kind(o) == PLAT_FS_DIR) {
        if (plat_fs_kind(marker) == PLAT_FS_FILE) {
            int ok = finish_swap(t, r, o, msg, sizeof msg);
            if (ok) plat_fs_unlink(pending);   // else kept: the next start tries the rest again
            if (ok) {
                result(backups_dir, "ok %s (finished after an interrupted start)", name);
                if (restored) *restored = 1;
                return SB_OK;
            }
            result(backups_dir, "failed %s: %s (retried at the next start; the old save is in %s)", name, msg, o);
            return say(why, why_cap, "%s", msg), SB_ERR_IO;
        }
        int ok = roll_back(t, r, o, msg, sizeof msg);
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: an earlier start stopped in the middle; %s", name,
               ok ? "the save was left as it was" : msg);
        return say(why, why_cap, "interrupted earlier"), SB_ERR_IO;
    }
    if (plat_fs_kind(r) != PLAT_FS_MISSING) remove_tree(r);   // an unpack that stopped: nothing was moved yet

    // 1. the archive checked whole again
    rc = zip_check(zip, NULL, NULL, NULL, NULL, msg, sizeof msg);
    if (rc != SB_OK) {
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: %s (%s); the save was not touched", name, save_backup_error(rc), msg);
        return say(why, why_cap, "%s", msg), rc;
    }
    // 2. the save as it is, as pre-restore-*.zip
    if (plat_fs_kind(t) == PLAT_FS_MISSING) plat_file_mkdir_p(t);
    if (plat_fs_kind(t) != PLAT_FS_DIR) {
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: %s is not a folder", name, t);
        return SB_ERR_NOPROFILE;
    }
    char pre[SAVE_BACKUP_NAME_MAX];
    rc = save_backup_create(t, backups_dir, SAVE_BACKUP_AUTO_LABEL, NULL, NULL, pre, sizeof pre, NULL, NULL, msg,
                            sizeof msg);
    if (rc != SB_OK) {
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: no pre-restore backup (%s: %s); the save was not touched", name,
               save_backup_error(rc), msg);
        return say(why, why_cap, "%s", msg), rc;
    }
    rt_log("save backup: %s backed up as %s before the restore", t, pre);
    // 3. unpacked into R, every file read back
    if (plat_fs_mkdir(r) != PLAT_FS_OK) rc = SB_ERR_IO, snprintf(msg, sizeof msg, "cannot make %s", r);
    else rc = zip_check(zip, unpack_cb, r, NULL, NULL, msg, sizeof msg);
    if (rc != SB_OK) {
        remove_tree(r);
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: %s (%s); the save was not touched", name, save_backup_error(rc), msg);
        return say(why, why_cap, "%s", msg), rc;
    }
    // 4. the swap: T's entries into O, the marker, R's entries into T, O gone
    int ok = plat_fs_mkdir(o) == PLAT_FS_OK;
    if (!ok) snprintf(msg, sizeof msg, "cannot make %s", o);
    if (ok) ok = move_all(t, o, 1, msg, sizeof msg);
    if (ok) {
        static const char phase[] = "the old save's entries; the restore finishes at the next start\n";
        ok = plat_file_write_atomic(marker, phase, sizeof phase - 1);
        if (!ok) snprintf(msg, sizeof msg, "cannot write %s", marker);
    }
    if (!ok) {
        char back[512] = "";
        int undone = roll_back(t, r, o, back, sizeof back);
        plat_fs_unlink(pending);
        result(backups_dir, "failed %s: %s; %s", name, msg,
               undone ? "the save was left as it was" : back);
        return say(why, why_cap, "%s", msg), SB_ERR_IO;
    }
    ok = finish_swap(t, r, o, msg, sizeof msg);
    if (!ok) {
        // undone the other way: T's new entries back into R, the marker gone, O's entries back into T. A step that
        // fails keeps .pending-restore, and the next start goes on from the state it finds (marker: finish; none:
        // roll back).
        char back[512] = "";
        int undone = move_all(t, r, 1, back, sizeof back) && plat_fs_unlink(marker) == PLAT_FS_OK &&
                     roll_back(t, r, o, back, sizeof back);
        if (undone) plat_fs_unlink(pending);
        result(backups_dir, "failed %s: %s; %s", name, msg,
               undone ? "the save was left as it was" : "retried at the next start");
        return say(why, why_cap, "%s", msg), SB_ERR_IO;
    }
    plat_fs_unlink(pending);
    plat_fs_sync_dir(backups_dir);
    result(backups_dir, "ok %s (the save before it: %s)", name, pre);
    if (restored) *restored = 1;
    return SB_OK;
}
