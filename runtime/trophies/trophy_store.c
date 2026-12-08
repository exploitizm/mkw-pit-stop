// The trophy save file: a small JSON document, read with a parser of its own (no library) and written to a .part
// file that is flushed and renamed over the old one, so a crash or a power cut mid-write leaves the previous file.
//
//   {
//     "schema": 1,
//     "game_id": "PPSA99193",
//     "trophies": {
//       "first_race": { "unlocked": true, "progress": 1, "unlocked_utc": 1765200000 },
//       "races_10": { "unlocked": false, "progress": 4, "unlocked_utc": 0 }
//     }
//   }
//
// Forward compatible: keys it does not know are skipped at every level, a larger schema number is read for the keys
// it knows, and the entry of an id the catalogue lacks (a newer version's trophy, read by an older one) is kept as its
// text and written back unchanged, so going back to an older build never loses it.
// SPDX-License-Identifier: MIT
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE) && !defined(_GNU_SOURCE)
#define _POSIX_C_SOURCE 200809L   // clock_gettime, nanosleep, fileno and fsync under a plain -std=c11
#endif
#include "trophy_store.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

#define FILE_MAX (1u << 20)   // a save file larger than this is not ours
#define DEPTH_MAX 32

static void say(char *why, size_t cap, const char *fmt, ...) {
    if (!why || !cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why, cap, fmt, ap);
    va_end(ap);
}

// ---- reading

typedef struct { const char *p, *end; } Cur;

static void ws(Cur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r')) c->p++;
}

static int eat(Cur *c, char ch) {
    ws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return 1;
    }
    return 0;
}

static int hex4(const char *p, unsigned *out) {
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char h = p[i];
        v <<= 4;
        if (h >= '0' && h <= '9') v |= (unsigned)(h - '0');
        else if (h >= 'a' && h <= 'f') v |= (unsigned)(h - 'a' + 10);
        else if (h >= 'A' && h <= 'F') v |= (unsigned)(h - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

// A string into out (cut to cap - 1 bytes; out may be NULL to skip it). \uXXXX becomes UTF-8; a lone surrogate '?'.
static int string(Cur *c, char *out, size_t cap) {
    ws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    size_t n = 0;
    while (c->p < c->end && *c->p != '"') {
        unsigned ch = (unsigned char)*c->p++;
        char buf[4];
        size_t len = 1;
        if (ch < 0x20) return 0;
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            char e = *c->p++;
            switch (e) {
            case '"': case '\\': case '/': buf[0] = e; break;
            case 'b': buf[0] = '\b'; break;
            case 'f': buf[0] = '\f'; break;
            case 'n': buf[0] = '\n'; break;
            case 'r': buf[0] = '\r'; break;
            case 't': buf[0] = '\t'; break;
            case 'u': {
                unsigned u;
                if (c->end - c->p < 4 || !hex4(c->p, &u)) return 0;
                c->p += 4;
                if (u >= 0xd800 && u <= 0xdfff) buf[0] = '?';
                else if (u < 0x80) buf[0] = (char)u;
                else if (u < 0x800) buf[0] = (char)(0xc0 | u >> 6), buf[1] = (char)(0x80 | (u & 0x3f)), len = 2;
                else buf[0] = (char)(0xe0 | u >> 12), buf[1] = (char)(0x80 | (u >> 6 & 0x3f)),
                     buf[2] = (char)(0x80 | (u & 0x3f)), len = 3;
                break;
            }
            default: return 0;
            }
        } else {
            buf[0] = (char)ch;
        }
        for (size_t i = 0; i < len; i++)
            if (out && n + 1 < cap) out[n++] = buf[i];
    }
    if (c->p >= c->end) return 0;
    c->p++;
    if (out && cap) out[n] = 0;
    return 1;
}

static int literal(Cur *c, const char *word) {
    size_t n = strlen(word);
    if ((size_t)(c->end - c->p) < n || memcmp(c->p, word, n)) return 0;
    c->p += n;
    return 1;
}

// A number as an integer: the fraction and exponent are checked and dropped (the file holds integers).
static int number(Cur *c, int64_t *out) {
    ws(c);
    int neg = c->p < c->end && *c->p == '-';
    if (neg) c->p++;
    if (c->p >= c->end || *c->p < '0' || *c->p > '9') return 0;
    uint64_t v = 0;
    int big = 0;
    while (c->p < c->end && *c->p >= '0' && *c->p <= '9') {
        unsigned d = (unsigned)(*c->p++ - '0');
        if (v > (UINT64_C(0x7fffffffffffffff) - d) / 10) big = 1;
        else v = v * 10 + d;
    }
    if (c->p < c->end && *c->p == '.') {
        c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return 0;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
    }
    if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
        c->p++;
        if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
        if (c->p >= c->end || *c->p < '0' || *c->p > '9') return 0;
        while (c->p < c->end && *c->p >= '0' && *c->p <= '9') c->p++;
        big = 1;   // 1e3 is not a count this file writes
    }
    if (big) v = UINT64_C(0x7fffffffffffffff);
    if (out) *out = neg ? -(int64_t)v : (int64_t)v;
    return 1;
}

static int value(Cur *c, int depth);

static int object_skip(Cur *c, int depth) {
    if (!eat(c, '{')) return 0;
    if (eat(c, '}')) return 1;
    do {
        if (!string(c, NULL, 0) || !eat(c, ':') || !value(c, depth + 1)) return 0;
    } while (eat(c, ','));
    return eat(c, '}');
}

static int array_skip(Cur *c, int depth) {
    if (!eat(c, '[')) return 0;
    if (eat(c, ']')) return 1;
    do {
        if (!value(c, depth + 1)) return 0;
    } while (eat(c, ','));
    return eat(c, ']');
}

static int value(Cur *c, int depth) {
    if (depth > DEPTH_MAX) return 0;
    ws(c);
    if (c->p >= c->end) return 0;
    switch (*c->p) {
    case '{': return object_skip(c, depth);
    case '[': return array_skip(c, depth);
    case '"': return string(c, NULL, 0);
    case 't': return literal(c, "true");
    case 'f': return literal(c, "false");
    case 'n': return literal(c, "null");
    default: return number(c, NULL);
    }
}

static int json_bool(Cur *c, int *out) {
    ws(c);
    if (literal(c, "true")) return *out = 1, 1;
    if (literal(c, "false")) return *out = 0, 1;
    return 0;
}

static int entry(Cur *c, TrophyStoreEntry *e) {
    ws(c);
    const char *start = c->p;
    if (!eat(c, '{')) return 0;
    if (!eat(c, '}')) {
        do {
            char key[32];
            if (!string(c, key, sizeof key) || !eat(c, ':')) return 0;
            int64_t v;
            if (!strcmp(key, "unlocked")) {
                if (!json_bool(c, &e->unlocked)) return 0;
            } else if (!strcmp(key, "progress")) {
                if (!number(c, &v)) return 0;
                e->progress = v < 0 ? 0 : v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
            } else if (!strcmp(key, "unlocked_utc")) {
                if (!number(c, &v)) return 0;
                e->unlocked_utc = v < 0 ? 0 : v;
            } else if (!value(c, 1)) {
                return 0;
            }
        } while (eat(c, ','));
        if (!eat(c, '}')) return 0;
    }
    size_t n = (size_t)(c->p - start);
    if (n < TROPHY_STORE_RAW_MAX && (e->raw = malloc(n + 1))) {
        memcpy(e->raw, start, n);
        e->raw[n] = 0;
    }
    return 1;
}

void trophy_store_free(TrophyStoreFile *file) {
    if (!file) return;
    for (int i = 0; i < file->count; i++) free(file->entries[i].raw);
    free(file->entries);
    memset(file, 0, sizeof *file);
}

static int parse(const char *text, size_t len, const char *game_id, TrophyStoreFile *out, char *why, size_t cap) {
    Cur c = {text, text + len};
    memset(out, 0, sizeof *out);
    out->entries = calloc(TROPHY_STORE_ENTRIES, sizeof *out->entries);
    if (!out->entries) return say(why, cap, "out of memory"), 0;
    int have_trophies = 0;
    if (!eat(&c, '{')) return say(why, cap, "not a JSON object"), 0;
    if (!eat(&c, '}')) {
        do {
            char key[32];
            if (!string(&c, key, sizeof key) || !eat(&c, ':')) return say(why, cap, "bad key"), 0;
            if (!strcmp(key, "schema")) {
                int64_t v;
                if (!number(&c, &v) || v < 1) return say(why, cap, "bad schema"), 0;
                out->schema = v > 1000000 ? 1000000 : (int)v;
            } else if (!strcmp(key, "game_id")) {
                char id[64];
                if (!string(&c, id, sizeof id)) return say(why, cap, "bad game_id"), 0;
                if (game_id && strcmp(id, game_id)) return say(why, cap, "another game's file (%s)", id), 0;
            } else if (!strcmp(key, "trophies")) {
                have_trophies = 1;
                if (!eat(&c, '{')) return say(why, cap, "trophies is not an object"), 0;
                if (eat(&c, '}')) continue;
                do {
                    TrophyStoreEntry scratch = {{0}, 0, 0, 0, NULL};
                    TrophyStoreEntry *e = out->count < TROPHY_STORE_ENTRIES ? &out->entries[out->count] : &scratch;
                    if (!string(&c, e->id, sizeof e->id) || !eat(&c, ':') || !entry(&c, e)) {
                        free(e->raw), e->raw = NULL;
                        return say(why, cap, "bad trophy entry"), 0;
                    }
                    if (e == &scratch) free(scratch.raw);   // past the limit: dropped
                    else if (e->id[0]) out->count++;
                    else free(e->raw), e->raw = NULL;
                } while (eat(&c, ','));
                if (!eat(&c, '}')) return say(why, cap, "trophies not closed"), 0;
            } else if (!value(&c, 1)) {
                return say(why, cap, "bad value of %s", key), 0;
            }
        } while (eat(&c, ','));
        if (!eat(&c, '}')) return say(why, cap, "object not closed"), 0;
    }
    ws(&c);
    if (c.p != c.end) return say(why, cap, "text after the object"), 0;
    if (!out->schema) return say(why, cap, "no schema"), 0;
    if (!have_trophies) return say(why, cap, "no trophies"), 0;
    return 1;
}

int trophy_store_load(const char *path, const char *game_id, TrophyStoreFile *out, char *why, size_t why_cap) {
    memset(out, 0, sizeof *out);
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (errno == ENOENT) return 0;
        say(why, why_cap, "cannot open (%s)", strerror(errno));
        return -1;
    }
    char *text = malloc(FILE_MAX + 1);
    size_t len = text ? fread(text, 1, FILE_MAX + 1, f) : 0;
    int err = ferror(f);
    fclose(f);
    if (!text || err || len > FILE_MAX) {
        free(text);
        say(why, why_cap, !text ? "out of memory" : err ? "read error" : "larger than 1 MiB");
        return -1;
    }
    text[len] = 0;
    int ok = parse(text, len, game_id, out, why, why_cap);
    free(text);
    if (!ok) {
        trophy_store_free(out);
        return -1;
    }
    return 1;
}

// ---- writing

typedef struct { char *s; size_t n, cap; int bad; } Buf;

static void put(Buf *b, const char *s, size_t n) {
    if (b->bad) return;
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 1024;
        while (cap < b->n + n + 1) cap *= 2;
        char *s2 = realloc(b->s, cap);
        if (!s2) {
            b->bad = 1;
            return;
        }
        b->s = s2, b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->n += n;
    b->s[b->n] = 0;
}

static void puts_(Buf *b, const char *s) { put(b, s, strlen(s)); }

static void putf(Buf *b, const char *fmt, ...) {
    char tmp[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) put(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void put_string(Buf *b, const char *s) {
    puts_(b, "\"");
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') {
            char e[2] = {'\\', (char)ch};
            put(b, e, 2);
        } else if (ch < 0x20) {
            putf(b, "\\u%04x", ch);
        } else {
            put(b, s, 1);
        }
    }
    puts_(b, "\"");
}

char *trophy_store_format(const char *game_id, const TrophyStoreState *states, int n, const TrophyStoreEntry *kept,
                          int n_kept, size_t *len) {
    Buf b = {0};
    puts_(&b, "{\n  \"schema\": 1,\n  \"game_id\": ");
    put_string(&b, game_id ? game_id : "");
    puts_(&b, ",\n  \"trophies\": {");
    int first = 1;
    for (int i = 0; i < n; i++) {
        puts_(&b, first ? "\n    " : ",\n    ");
        first = 0;
        put_string(&b, states[i].id);
        putf(&b, ": { \"unlocked\": %s, \"progress\": %u, \"unlocked_utc\": %lld }",
             states[i].unlocked ? "true" : "false", states[i].progress, (long long)states[i].unlocked_utc);
    }
    for (int i = 0; i < n_kept; i++) {
        if (!kept[i].raw) continue;
        puts_(&b, first ? "\n    " : ",\n    ");
        first = 0;
        put_string(&b, kept[i].id);
        puts_(&b, ": ");
        puts_(&b, kept[i].raw);
    }
    puts_(&b, first ? "}\n}\n" : "\n  }\n}\n");
    if (b.bad) {
        free(b.s);
        return NULL;
    }
    if (len) *len = b.n;
    return b.s;
}

int trophy_store_save(const char *path, const char *game_id, const TrophyStoreState *states, int n,
                      const TrophyStoreEntry *kept, int n_kept, char *why, size_t why_cap) {
    size_t len = 0;
    char *text = trophy_store_format(game_id, states, n, kept, n_kept, &len);
    if (!text) return say(why, why_cap, "out of memory"), 0;
    char part[1100];
    if ((size_t)snprintf(part, sizeof part, "%s.part", path) >= sizeof part) {
        free(text);
        return say(why, why_cap, "path too long"), 0;
    }
    FILE *f = fopen(part, "wb");
    if (!f) {
        free(text);
        return say(why, why_cap, "cannot create %s (%s)", part, strerror(errno)), 0;
    }
    int ok = fwrite(text, 1, len, f) == len && fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = fclose(f) == 0 && ok;
    free(text);
    if (!ok) {
        remove(part);
        return say(why, why_cap, "cannot write %s", part), 0;
    }
#ifdef _WIN32
    ok = MoveFileExA(part, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    ok = rename(part, path) == 0;
#endif
    if (!ok) {
        say(why, why_cap, "cannot rename %s (%s)", part, strerror(errno));
        remove(part);
    }
    return ok;
}
