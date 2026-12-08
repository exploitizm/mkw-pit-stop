// GameBanana's apiv11 URLs and answers (gb_api.h). The queries are tools/mod/gamebanana.py's, which the start screen
// has used since its GameBanana tab shipped; this is the same client in C for Pit Stop, where no Python runs (PS5).
#include "gb_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gb_json.h"

static const char *const SORTS[GB_SORT_COUNT] = {"Generic_MostDownloaded", "Generic_Newest", "Generic_MostLiked"};

int gb_api_list_url(char *out, size_t cap, int sort, int page) {
    if (sort < 0 || sort >= GB_SORT_COUNT) sort = GB_SORT_DOWNLOADS;
    if (page < 1) page = 1;
    // _aFilters[Generic_Game] with its brackets percent-encoded
    int n = snprintf(out, cap, GB_API "/Mod/Index?_aFilters%%5BGeneric_Game%%5D=%d&_nPage=%d&_nPerpage=%d&_sSort=%s",
                     GB_GAME_ID, page, GB_PER_PAGE, SORTS[sort]);
    return n > 0 && (size_t)n < cap;
}

int gb_api_search_url(char *out, size_t cap, const char *query, int page) {
    if (page < 1) page = 1;
    char enc[512];
    size_t w = 0;
    for (const unsigned char *q = (const unsigned char *)(query ? query : ""); *q; q++) {
        if (w + 4 >= sizeof enc) return 0;
        unsigned char c = *q;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-_.~", c))
            enc[w++] = (char)c;
        else
            w += (size_t)snprintf(enc + w, sizeof enc - w, "%%%02X", c);
    }
    enc[w] = 0;
    if (!w) return 0;
    int n = snprintf(out, cap,
                     GB_API "/Util/Search/Results?_sSearchString=%s&_idGameRow=%d&_sModelName=Mod&_nPage=%d&_nPerpage=%d",
                     enc, GB_GAME_ID, page, GB_PER_PAGE);
    return n > 0 && (size_t)n < cap;
}

int gb_api_profile_url(char *out, size_t cap, int64_t id) {
    if (id <= 0) return 0;
    int n = snprintf(out, cap, GB_API "/Mod/%lld/ProfilePage", (long long)id);
    return n > 0 && (size_t)n < cap;
}

int gb_api_url_allowed(const char *url) {
    static const char scheme[] = "https://";
    if (!url || strncmp(url, scheme, sizeof scheme - 1)) return 0;
    const char *h = url + sizeof scheme - 1;
    size_t n = strcspn(h, "/?#");
    if (!n || n > 64 || memchr(h, '@', n) || memchr(h, ':', n)) return 0;   // no user, no port
    char host[65];
    memcpy(host, h, n);
    host[n] = 0;
    for (char *c = host; *c; c++)
        if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    for (const char *p = url; *p; p++)
        if ((unsigned char)*p <= ' ' || *p == '\\') return 0;
    // a download goes gamebanana.com/dl -> files.gamebanana.com -> filecacheNN.gamebanana.com (08/12/2026): any host
    // under gamebanana.com, as tools/mod/gamebanana.py accepts
    for (const char *c = host; *c; c++)
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '.')) return 0;
    static const char base[] = "gamebanana.com";
    size_t hn = strlen(host), bn = sizeof base - 1;
    return !strcmp(host, base) || (hn > bn + 1 && host[hn - bn - 1] == '.' && !strcmp(host + hn - bn, base) &&
                                   host[0] != '.' && !strstr(host, ".."));
}

int gb_api_archive_kind(const char *name) {
    const char *dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return GB_ARCH_OTHER;
    char ext[8] = "";
    size_t i = 0;
    for (dot++; *dot && i + 1 < sizeof ext; dot++) ext[i++] = (char)(*dot >= 'A' && *dot <= 'Z' ? *dot + 32 : *dot);
    ext[i] = 0;
    if (!strcmp(ext, "zip")) return GB_ARCH_ZIP;
    if (!strcmp(ext, "rar")) return GB_ARCH_RAR;
    if (!strcmp(ext, "7z")) return GB_ARCH_7Z;
    return GB_ARCH_OTHER;
}

// ---- HTML to plain text
static int starts_ci(const char *s, const char *word) {
    for (; *word; s++, word++) {
        char c = *s >= 'A' && *s <= 'Z' ? (char)(*s + 32) : *s;
        if (c != *word) return 0;
    }
    return 1;
}

size_t gb_api_plain(const char *html, char *out, size_t cap) {
    if (!cap) return 0;
    size_t w = 0;
    int space = 1, lines = 2;   // nothing written yet: leading blanks are dropped
    for (const char *s = html ? html : ""; *s && w + 4 < cap;) {
        if (*s == '<') {
            const char *e = strchr(s, '>');
            if (!e) break;
            const char *t = s + 1;
            if (*t == '/') t++;
            if (starts_ci(t, "br") || starts_ci(t, "p") || starts_ci(t, "li") || starts_ci(t, "div") ||
                (t[0] == 'h' && t[1] >= '1' && t[1] <= '6')) {
                if (!lines && w) out[w++] = '\n', lines++;   // blank lines fold, as gamebanana.py does
                space = 1;
            }
            s = e + 1;
            continue;
        }
        char c = *s;
        const char *rep = NULL;
        size_t adv = 1;
        if (c == '&') {
            static const struct { const char *ent, *txt; } ents[] = {
                {"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&apos;", "'"},
                {"&nbsp;", " "},
            };
            for (size_t k = 0; k < sizeof ents / sizeof *ents; k++)
                if (!strncmp(s, ents[k].ent, strlen(ents[k].ent))) rep = ents[k].txt, adv = strlen(ents[k].ent);
        }
        if (c == '\r' || c == '\n' || c == '\t') c = ' ';
        if (!rep && c == ' ') {
            if (!space) out[w++] = ' ', space = 1;
            s++;
            continue;
        }
        if (rep) {
            for (const char *r = rep; *r && w + 1 < cap; r++) out[w++] = *r;
        } else {
            out[w++] = c;
        }
        space = 0, lines = 0;
        s += adv;
    }
    while (w && (out[w - 1] == ' ' || out[w - 1] == '\n')) w--;
    // never end inside a UTF-8 sequence that the cap cut
    size_t k = w;
    while (k && ((unsigned char)out[k - 1] & 0xc0) == 0x80) k--;
    if (k && (unsigned char)out[k - 1] >= 0xc0) {
        unsigned char lead = (unsigned char)out[k - 1];
        size_t need = (lead >> 5) == 6 ? 2 : (lead >> 4) == 14 ? 3 : 4;
        if (w - (k - 1) < need) w = k - 1;
    }
    out[w] = 0;
    return w;
}

// ---- answers
static void str_at(const GbJson *j, int node, char *out, size_t cap) { gb_json_str(j, node, out, cap); }

static void parse_row(const GbJson *j, int r, GbModRow *m) {
    memset(m, 0, sizeof *m);
    m->id = gb_json_int(j, gb_json_get(j, r, "_idRow"), 0);
    str_at(j, gb_json_get(j, r, "_sName"), m->name, sizeof m->name);
    str_at(j, gb_json_path(j, r, "_aSubmitter", "_sName", NULL), m->author, sizeof m->author);
    str_at(j, gb_json_path(j, r, "_aRootCategory", "_sName", NULL), m->category, sizeof m->category);
    str_at(j, gb_json_get(j, r, "_sVersion"), m->version, sizeof m->version);
    m->likes = gb_json_int(j, gb_json_get(j, r, "_nLikeCount"), 0);
    m->views = gb_json_int(j, gb_json_get(j, r, "_nViewCount"), 0);
    m->date = gb_json_int(j, gb_json_get(j, r, "_tsDateAdded"), 0);
    m->rated = gb_json_bool(j, gb_json_get(j, r, "_bHasContentRatings"), 0);
    str_at(j, gb_json_get(j, r, "_sInitialVisibility"), m->vis, sizeof m->vis);
    if (!m->vis[0]) snprintf(m->vis, sizeof m->vis, "show");
    int img = gb_json_at(j, gb_json_path(j, r, "_aPreviewMedia", "_aImages", NULL), 0);
    if (img >= 0) {
        char base[160], file[96];
        str_at(j, gb_json_get(j, img, "_sBaseUrl"), base, sizeof base);
        if (!gb_json_str(j, gb_json_get(j, img, "_sFile220"), file, sizeof file))
            str_at(j, gb_json_get(j, img, "_sFile"), file, sizeof file);
        if (base[0] && file[0]) {
            char url[sizeof m->thumb + 8];
            snprintf(url, sizeof url, "%s/%s", base, file);
            if (strlen(url) < sizeof m->thumb && gb_json_type(j, img) == GB_JOBJ) snprintf(m->thumb, sizeof m->thumb, "%s", url);
        }
    }
}

int gb_api_parse_list(const char *json, size_t n, int page, GbList *out, char *why, size_t why_cap) {
    memset(out, 0, sizeof *out);
    GbJson j;
    if (!gb_json_parse(&j, json, n, 0)) {
        snprintf(why, why_cap, "the listing is not JSON");
        return 0;
    }
    int recs = gb_json_get(&j, 0, "_aRecords");
    if (gb_json_type(&j, recs) != GB_JARR) {
        snprintf(why, why_cap, "the listing has no _aRecords");
        gb_json_free(&j);
        return 0;
    }
    for (uint32_t i = 0; out->n < GB_PER_PAGE; i++) {
        int r = gb_json_at(&j, recs, i);
        if (r < 0) break;
        if (gb_json_type(&j, r) != GB_JOBJ) continue;
        char model[16];
        if (gb_json_str(&j, gb_json_get(&j, r, "_sModelName"), model, sizeof model) && strcmp(model, "Mod")) continue;
        parse_row(&j, r, &out->rows[out->n]);
        if (out->rows[out->n].id > 0) out->n++;
    }
    int meta = gb_json_get(&j, 0, "_aMetadata");
    out->total = gb_json_int(&j, gb_json_get(&j, meta, "_nRecordCount"), out->n);
    // the search answers with its own page size whatever was asked (15 on 08/12/2026)
    int64_t per = gb_json_int(&j, gb_json_get(&j, meta, "_nPerpage"), GB_PER_PAGE);
    if (per < 1) per = GB_PER_PAGE;
    out->page = page < 1 ? 1 : page;
    out->pages = (int)((out->total + per - 1) / per);
    if (out->pages < out->page) out->pages = out->page;
    gb_json_free(&j);
    return 1;
}

static void lower_hex(char *s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'F') *s = (char)(*s + 32);
}

int gb_api_parse_profile(const char *json, size_t n, GbMod *out, char *why, size_t why_cap) {
    memset(out, 0, sizeof *out);
    GbJson j;
    if (!gb_json_parse(&j, json, n, 0)) {
        snprintf(why, why_cap, "the mod's page is not JSON");
        return 0;
    }
    int ok = 0;
    if (gb_json_type(&j, 0) != GB_JOBJ) {
        snprintf(why, why_cap, "the mod's page is not an object");
        goto done;
    }
    if (gb_json_int(&j, gb_json_path(&j, 0, "_aGame", "_idRow", NULL), 0) != GB_GAME_ID) {
        snprintf(why, why_cap, "not a Mario Kart World mod");
        goto done;
    }
    out->id = gb_json_int(&j, gb_json_get(&j, 0, "_idRow"), 0);
    if (out->id <= 0) {
        snprintf(why, why_cap, "the mod's page has no id");
        goto done;
    }
    str_at(&j, gb_json_get(&j, 0, "_sName"), out->name, sizeof out->name);
    str_at(&j, gb_json_path(&j, 0, "_aSubmitter", "_sName", NULL), out->author, sizeof out->author);
    str_at(&j, gb_json_path(&j, 0, "_aCategory", "_sName", NULL), out->category, sizeof out->category);
    str_at(&j, gb_json_get(&j, 0, "_sVersion"), out->version, sizeof out->version);
    str_at(&j, gb_json_get(&j, 0, "_sProfileUrl"), out->url, sizeof out->url);
    str_at(&j, gb_json_get(&j, 0, "_sInitialVisibility"), out->vis, sizeof out->vis);
    if (!out->vis[0]) snprintf(out->vis, sizeof out->vis, "show");
    out->updated = gb_json_int(&j, gb_json_get(&j, 0, "_tsDateModified"), 0);
    out->downloads = gb_json_int(&j, gb_json_get(&j, 0, "_nDownloadCount"), 0);
    out->likes = gb_json_int(&j, gb_json_get(&j, 0, "_nLikeCount"), 0);
    {
        // the description and the license are HTML; a Creative Commons badge is named by its link
        static char html[64 << 10];   // the worker is the only caller
        gb_json_str(&j, gb_json_get(&j, 0, "_sText"), html, sizeof html);
        gb_api_plain(html, out->text, sizeof out->text);
        gb_json_str(&j, gb_json_get(&j, 0, "_sLicense"), html, sizeof html);
        const char *cc = strstr(html, "creativecommons.org/licenses/");
        if (cc) {
            char kind[24] = "", ver[8] = "";
            if (sscanf(cc + 29, "%23[a-z-]/%7[0-9.]", kind, ver) == 2) {
                for (char *c = kind; *c; c++)
                    if (*c >= 'a' && *c <= 'z') *c = (char)(*c - 32);
                snprintf(out->license, sizeof out->license, "CC %s %s", kind, ver);
            }
        }
        if (!out->license[0]) gb_api_plain(html, out->license, sizeof out->license);
    }
    {
        int cr = gb_json_get(&j, 0, "_aContentRatings");
        if (gb_json_type(&j, cr) == GB_JOBJ) {
            size_t w = 0;
            for (int k = j.nodes[cr].first; k >= 0 && w + 4 < sizeof out->ratings; k = j.nodes[k].next) {
                char v[64];
                gb_json_str(&j, j.nodes[k].first, v, sizeof v);
                if (!v[0]) continue;
                w += (size_t)snprintf(out->ratings + w, sizeof out->ratings - w, "%s%s", w ? ", " : "", v);
                if (w >= sizeof out->ratings) w = sizeof out->ratings - 1;
            }
        }
    }
    {
        int files = gb_json_get(&j, 0, "_aFiles");
        for (uint32_t i = 0; out->nfiles < GB_FILES_MAX; i++) {
            int f = gb_json_at(&j, files, i);
            if (f < 0) break;
            if (gb_json_type(&j, f) != GB_JOBJ) continue;
            GbFile *g = &out->files[out->nfiles];
            memset(g, 0, sizeof *g);
            g->id = gb_json_int(&j, gb_json_get(&j, f, "_idRow"), 0);
            if (g->id <= 0) continue;
            str_at(&j, gb_json_get(&j, f, "_sFile"), g->name, sizeof g->name);
            g->size = gb_json_int(&j, gb_json_get(&j, f, "_nFilesize"), 0);
            str_at(&j, gb_json_get(&j, f, "_sMd5Checksum"), g->md5, sizeof g->md5);
            lower_hex(g->md5);
            if (strlen(g->md5) != 32 || strspn(g->md5, "0123456789abcdef") != 32) g->md5[0] = 0;
            str_at(&j, gb_json_get(&j, f, "_sAvResult"), g->scan, sizeof g->scan);
            str_at(&j, gb_json_get(&j, f, "_sDownloadUrl"), g->url, sizeof g->url);
            if (!g->url[0]) snprintf(g->url, sizeof g->url, "https://gamebanana.com/dl/%lld", (long long)g->id);
            char note[400];
            gb_json_str(&j, gb_json_get(&j, f, "_sDescription"), note, sizeof note);
            gb_api_plain(note, g->note, sizeof g->note);
            g->archive = gb_api_archive_kind(g->name);
            out->nfiles++;
        }
    }
    ok = 1;
done:
    gb_json_free(&j);
    return ok;
}
