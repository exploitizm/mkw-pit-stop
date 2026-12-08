// A small JSON reader (gb_json.h), written for the GameBanana browser: recursive descent over the text into a flat node
// table, with a depth limit and a node limit so a hostile or truncated answer fails cleanly instead of exhausting the
// stack or memory.
#include "gb_json.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    GbJson *j;
    size_t pos;
    uint32_t max;
} Parser;

static void skip_ws(Parser *p) {
    const char *t = p->j->text;
    while (p->pos < p->j->size && (t[p->pos] == ' ' || t[p->pos] == '\t' || t[p->pos] == '\n' || t[p->pos] == '\r'))
        p->pos++;
}

static int new_node(Parser *p, uint8_t type) {
    GbJson *j = p->j;
    if (j->n >= p->max) return -1;
    if (j->n == j->cap) {
        uint32_t cap = j->cap ? j->cap * 2 : 256;
        if (cap > p->max) cap = p->max;
        GbJsonNode *nodes = realloc(j->nodes, (size_t)cap * sizeof *nodes);
        if (!nodes) return -1;
        j->nodes = nodes, j->cap = cap;
    }
    GbJsonNode *n = &j->nodes[j->n];
    memset(n, 0, sizeof *n);
    n->type = type, n->first = n->next = -1;
    return (int)j->n++;
}

static int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// A string's body, from just after its opening quote to just after its closing one: validated, not unescaped.
static int scan_string(Parser *p, uint32_t *start, uint32_t *len) {
    const char *t = p->j->text;
    size_t s = p->pos;
    while (p->pos < p->j->size) {
        unsigned char c = (unsigned char)t[p->pos];
        if (c == '"') {
            *start = (uint32_t)s, *len = (uint32_t)(p->pos - s);
            p->pos++;
            return 1;
        }
        if (c < 0x20) return 0;
        if (c == '\\') {
            if (++p->pos >= p->j->size) return 0;
            char e = t[p->pos];
            if (e == 'u') {
                if (p->pos + 4 >= p->j->size) return 0;
                for (int k = 1; k <= 4; k++)
                    if (hexval(t[p->pos + k]) < 0) return 0;
                p->pos += 4;
            } else if (!strchr("\"\\/bfnrt", e)) {
                return 0;
            }
        }
        p->pos++;
    }
    return 0;
}

static int parse_value(Parser *p, int depth);

static int parse_container(Parser *p, int depth, int obj) {
    int self = new_node(p, obj ? GB_JOBJ : GB_JARR);
    if (self < 0) return -1;
    p->j->nodes[self].start = (uint32_t)(p->pos - 1);
    skip_ws(p);
    char close = obj ? '}' : ']';
    int last = -1;
    if (p->pos < p->j->size && p->j->text[p->pos] == close) {
        p->pos++;
        p->j->nodes[self].len = (uint32_t)(p->pos - p->j->nodes[self].start);
        return self;
    }
    for (;;) {
        skip_ws(p);
        int child;
        if (obj) {
            if (p->pos >= p->j->size || p->j->text[p->pos] != '"') return -1;
            p->pos++;
            child = new_node(p, GB_JSTR);
            if (child < 0) return -1;
            uint32_t s, l;
            if (!scan_string(p, &s, &l)) return -1;
            p->j->nodes[child].start = s, p->j->nodes[child].len = l;
            skip_ws(p);
            if (p->pos >= p->j->size || p->j->text[p->pos] != ':') return -1;
            p->pos++;
            int v = parse_value(p, depth + 1);
            if (v < 0) return -1;
            p->j->nodes[child].first = v;
        } else {
            child = parse_value(p, depth + 1);
            if (child < 0) return -1;
        }
        if (last < 0) p->j->nodes[self].first = child;
        else p->j->nodes[last].next = child;
        last = child;
        p->j->nodes[self].count++;
        skip_ws(p);
        if (p->pos >= p->j->size) return -1;
        char c = p->j->text[p->pos++];
        if (c == close) break;
        if (c != ',') return -1;
    }
    p->j->nodes[self].len = (uint32_t)(p->pos - p->j->nodes[self].start);
    return self;
}

static int literal(Parser *p, const char *word) {
    size_t n = strlen(word);
    if (p->pos + n > p->j->size || memcmp(p->j->text + p->pos, word, n)) return 0;
    p->pos += n;
    return 1;
}

static int parse_value(Parser *p, int depth) {
    if (depth > GB_JSON_DEPTH) return -1;
    skip_ws(p);
    if (p->pos >= p->j->size) return -1;
    const char *t = p->j->text;
    char c = t[p->pos];
    size_t at = p->pos;
    if (c == '{' || c == '[') {
        p->pos++;
        return parse_container(p, depth, c == '{');
    }
    if (c == '"') {
        p->pos++;
        int n = new_node(p, GB_JSTR);
        if (n < 0) return -1;
        uint32_t s, l;
        if (!scan_string(p, &s, &l)) return -1;
        p->j->nodes[n].start = s, p->j->nodes[n].len = l;
        return n;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        int is_null = c == 'n';
        if (!literal(p, c == 't' ? "true" : c == 'f' ? "false" : "null")) return -1;
        int n = new_node(p, is_null ? GB_JNULL : GB_JBOOL);
        if (n < 0) return -1;
        p->j->nodes[n].truth = c == 't';
        p->j->nodes[n].start = (uint32_t)at, p->j->nodes[n].len = (uint32_t)(p->pos - at);
        return n;
    }
    // a number: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?
    size_t i = p->pos;
    if (i < p->j->size && t[i] == '-') i++;
    if (i >= p->j->size) return -1;
    if (t[i] == '0') i++;
    else if (t[i] >= '1' && t[i] <= '9') while (i < p->j->size && t[i] >= '0' && t[i] <= '9') i++;
    else return -1;
    if (i < p->j->size && t[i] == '.') {
        size_t d = ++i;
        while (i < p->j->size && t[i] >= '0' && t[i] <= '9') i++;
        if (i == d) return -1;
    }
    if (i < p->j->size && (t[i] == 'e' || t[i] == 'E')) {
        i++;
        if (i < p->j->size && (t[i] == '+' || t[i] == '-')) i++;
        size_t d = i;
        while (i < p->j->size && t[i] >= '0' && t[i] <= '9') i++;
        if (i == d) return -1;
    }
    int n = new_node(p, GB_JNUM);
    if (n < 0) return -1;
    p->j->nodes[n].start = (uint32_t)at, p->j->nodes[n].len = (uint32_t)(i - at);
    p->pos = i;
    return n;
}

int gb_json_parse(GbJson *j, const char *text, size_t size, uint32_t max_nodes) {
    memset(j, 0, sizeof *j);
    if (!text || size >= UINT32_MAX) return 0;
    j->text = text, j->size = size;
    Parser p = {j, 0, max_nodes ? max_nodes : (uint32_t)(size / 2 + 16)};
    int root = parse_value(&p, 0);
    skip_ws(&p);
    if (root != 0 || p.pos != size) {
        gb_json_free(j);
        return 0;
    }
    return 1;
}

void gb_json_free(GbJson *j) {
    free(j->nodes);
    memset(j, 0, sizeof *j);
}

static const GbJsonNode *node_of(const GbJson *j, int n) {
    return j && n >= 0 && (uint32_t)n < j->n ? &j->nodes[n] : NULL;
}

int gb_json_type(const GbJson *j, int n) {
    const GbJsonNode *x = node_of(j, n);
    return x ? x->type : -1;
}

// Compares a key node's raw text with key; keys with escapes are compared unescaped.
static int key_is(const GbJson *j, const GbJsonNode *k, const char *key) {
    size_t n = strlen(key);
    if (!memchr(j->text + k->start, '\\', k->len)) return k->len == n && !memcmp(j->text + k->start, key, n);
    char buf[256];
    int idx = (int)(k - j->nodes);
    size_t got = gb_json_str(j, idx, buf, sizeof buf);
    return got == n && !memcmp(buf, key, n);
}

int gb_json_get(const GbJson *j, int obj, const char *key) {
    const GbJsonNode *o = node_of(j, obj);
    if (!o || o->type != GB_JOBJ || !key) return -1;
    for (int k = o->first; k >= 0; k = j->nodes[k].next)
        if (key_is(j, &j->nodes[k], key)) return j->nodes[k].first;
    return -1;
}

int gb_json_at(const GbJson *j, int arr, uint32_t i) {
    const GbJsonNode *a = node_of(j, arr);
    if (!a || a->type != GB_JARR || i >= a->count) return -1;
    int k = a->first;
    while (i-- && k >= 0) k = j->nodes[k].next;
    return k;
}

int gb_json_path(const GbJson *j, int node, ...) {
    va_list ap;
    va_start(ap, node);
    for (const char *key; node >= 0 && (key = va_arg(ap, const char *));) node = gb_json_get(j, node, key);
    va_end(ap);
    return node;
}

static size_t put_utf8(char *out, size_t at, size_t cap, uint32_t cp) {
    char b[4];
    size_t n;
    if (cp < 0x80) b[0] = (char)cp, n = 1;
    else if (cp < 0x800) b[0] = (char)(0xc0 | cp >> 6), b[1] = (char)(0x80 | (cp & 0x3f)), n = 2;
    else if (cp < 0x10000)
        b[0] = (char)(0xe0 | cp >> 12), b[1] = (char)(0x80 | ((cp >> 6) & 0x3f)), b[2] = (char)(0x80 | (cp & 0x3f)), n = 3;
    else
        b[0] = (char)(0xf0 | cp >> 18), b[1] = (char)(0x80 | ((cp >> 12) & 0x3f)),
        b[2] = (char)(0x80 | ((cp >> 6) & 0x3f)), b[3] = (char)(0x80 | (cp & 0x3f)), n = 4;
    if (at + n >= cap) return 0;   // a whole character or none
    memcpy(out + at, b, n);
    return n;
}

static uint32_t hex4(const char *s) {
    return (uint32_t)(hexval(s[0]) << 12 | hexval(s[1]) << 8 | hexval(s[2]) << 4 | hexval(s[3]));
}

size_t gb_json_str(const GbJson *j, int node, char *out, size_t cap) {
    if (!out || !cap) return 0;
    out[0] = 0;
    const GbJsonNode *x = node_of(j, node);
    if (!x || x->type == GB_JNULL || x->type == GB_JARR || x->type == GB_JOBJ) return 0;
    const char *s = j->text + x->start, *e = s + x->len;
    size_t w = 0;
    if (x->type != GB_JSTR) {
        size_t n = x->len < cap - 1 ? x->len : cap - 1;
        memcpy(out, s, n);
        out[n] = 0;
        return n;
    }
    while (s < e) {
        uint32_t cp;
        if (*s != '\\') {
            // copy one whole UTF-8 sequence (the text was not validated as UTF-8: a stray byte is copied as it is)
            unsigned char c = (unsigned char)*s;
            size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
            if (s + n > e) n = (size_t)(e - s);
            if (w + n >= cap) break;
            memcpy(out + w, s, n);
            w += n, s += n;
            continue;
        }
        s++;
        switch (*s) {
        case 'b': cp = '\b'; break;
        case 'f': cp = '\f'; break;
        case 'n': cp = '\n'; break;
        case 'r': cp = '\r'; break;
        case 't': cp = '\t'; break;
        case 'u':
            cp = hex4(s + 1);
            s += 4;
            if (cp >= 0xd800 && cp < 0xdc00 && e - s >= 7 && s[1] == '\\' && s[2] == 'u') {
                uint32_t lo = hex4(s + 3);
                if (lo >= 0xdc00 && lo < 0xe000) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    s += 6;
                } else {
                    cp = 0xfffd;
                }
            } else if (cp >= 0xd800 && cp < 0xe000) {
                cp = 0xfffd;   // a lone surrogate
            }
            break;
        default: cp = (unsigned char)*s; break;   // \" \\ \/
        }
        s++;
        if (cp == 0) cp = 0xfffd;   // no NUL inside a C string
        size_t n = put_utf8(out, w, cap, cp);
        if (!n) break;
        w += n;
    }
    out[w] = 0;
    return w;
}

int64_t gb_json_int(const GbJson *j, int node, int64_t def) {
    const GbJsonNode *x = node_of(j, node);
    if (!x || (x->type != GB_JNUM && x->type != GB_JSTR) || !x->len || x->len > 30) return def;
    char buf[32];
    memcpy(buf, j->text + x->start, x->len);
    buf[x->len] = 0;
    char *end;
    long long v = strtoll(buf, &end, 10);
    if (end == buf) return def;
    return (int64_t)v;
}

int gb_json_bool(const GbJson *j, int node, int def) {
    const GbJsonNode *x = node_of(j, node);
    if (!x) return def;
    if (x->type == GB_JBOOL) return x->truth;
    if (x->type == GB_JNUM) return gb_json_int(j, node, 0) != 0;
    return def;
}
