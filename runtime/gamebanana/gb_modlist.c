// The MKW_MODS list as text (gb_modlist.h). Parsing matches romfs.c's: commas, spaces and tabs trimmed, repeats once.
#include "gb_modlist.h"

#include <stdio.h>
#include <string.h>

int gb_mods_name_ok(const char *name) {
    size_t n = name ? strlen(name) : 0;
    if (!n || n >= GB_MOD_NAME || name[0] == '.' || name[0] == ' ' || name[n - 1] == ' ') return 0;
    for (const unsigned char *c = (const unsigned char *)name; *c; c++) {
        int ok = (*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == ' ' ||
                 *c == '-' || *c == '_' || *c == '.' || *c >= 0x80;   // the start screen keeps imported UTF-8 names
        if (!ok) return 0;
    }
    return 1;
}

int gb_mods_parse(const char *list, char names[][GB_MOD_NAME], int max) {
    int n = 0;
    const char *s = list ? list : "";
    while (*s && n < max) {
        const char *e = strchr(s, ',');
        size_t len = e ? (size_t)(e - s) : strlen(s);
        const char *a = s, *b = s + len;
        while (a < b && (*a == ' ' || *a == '\t')) a++;
        while (b > a && (b[-1] == ' ' || b[-1] == '\t')) b--;
        size_t k = (size_t)(b - a);
        if (k && k < GB_MOD_NAME) {
            char t[GB_MOD_NAME];
            memcpy(t, a, k);
            t[k] = 0;
            int seen = 0;
            for (int i = 0; i < n && !seen; i++) seen = !strcmp(names[i], t);
            if (!seen) memcpy(names[n++], t, k + 1);
        }
        if (!e) break;
        s = e + 1;
    }
    return n;
}

int gb_mods_position(const char *list, const char *name) {
    char names[GB_MODS_MAX][GB_MOD_NAME];
    int n = gb_mods_parse(list, names, GB_MODS_MAX);
    for (int i = 0; i < n; i++)
        if (name && !strcmp(names[i], name)) return i + 1;
    return 0;
}

int gb_mods_has(const char *list, const char *name) { return gb_mods_position(list, name) > 0; }

static int join(char names[][GB_MOD_NAME], int n, char *out, size_t cap) {
    if (!cap) return 0;
    size_t w = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        size_t k = strlen(names[i]);
        if (w + k + (i ? 1 : 0) + 1 > cap) return 0;
        if (i) out[w++] = ',';
        memcpy(out + w, names[i], k);
        w += k;
        out[w] = 0;
    }
    return 1;
}

int gb_mods_set(const char *list, const char *name, int on, char *out, size_t cap) {
    if (!name || !*name || (on && !gb_mods_name_ok(name))) return 0;   // a hand-written odd name can still go off
    char names[GB_MODS_MAX + 1][GB_MOD_NAME];
    int n = gb_mods_parse(list, names, GB_MODS_MAX);
    int at = -1;
    for (int i = 0; i < n; i++)
        if (!strcmp(names[i], name)) at = i;
    if (on && at < 0) {
        if (n >= GB_MODS_MAX) return 0;
        snprintf(names[n++], GB_MOD_NAME, "%s", name);
    } else if (!on && at >= 0) {
        memmove(names[at], names[at + 1], (size_t)(n - at - 1) * GB_MOD_NAME);
        n--;
    }
    return join(names, n, out, cap);
}

int gb_mods_move(const char *list, const char *name, int delta, char *out, size_t cap) {
    char names[GB_MODS_MAX][GB_MOD_NAME];
    int n = gb_mods_parse(list, names, GB_MODS_MAX);
    int at = -1;
    for (int i = 0; i < n; i++)
        if (name && !strcmp(names[i], name)) at = i;
    if (at < 0) return 0;
    int to = at + (delta < 0 ? -1 : delta > 0 ? 1 : 0);
    if (to >= 0 && to < n && to != at) {
        char t[GB_MOD_NAME];
        memcpy(t, names[at], GB_MOD_NAME);
        memcpy(names[at], names[to], GB_MOD_NAME);
        memcpy(names[to], t, GB_MOD_NAME);
    }
    return join(names, n, out, cap);
}
