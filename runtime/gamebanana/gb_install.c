// A mod zip into <game>/mods (gb_install.h).
#include "gb_install.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gb_json.h"
#include "platform/platform.h"

typedef struct {
    char *buf;
    size_t len, cap;
    int ok;
} Buf;

static void put(Buf *b, const char *s, size_t n) {
    if (!b->ok) return;
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap * 2 : 4096;
        while (cap < b->len + n + 1) cap *= 2;
        char *p = realloc(b->buf, cap);
        if (!p) {
            b->ok = 0;
            return;
        }
        b->buf = p, b->cap = cap;
    }
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}

static void puts_(Buf *b, const char *s) { put(b, s, strlen(s)); }

static void put_json_str(Buf *b, const char *s) {
    puts_(b, "\"");
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        char esc[8];
        if (*c == '"' || *c == '\\') esc[0] = '\\', esc[1] = (char)*c, esc[2] = 0;
        else if (*c < 0x20) snprintf(esc, sizeof esc, "\\u%04x", *c);
        else esc[0] = (char)*c, esc[1] = 0;
        puts_(b, esc);
    }
    puts_(b, "\"");
}

void gb_install_folder(int64_t mod_id, const char *name, char out[GB_MOD_NAME]) {
    int n = snprintf(out, GB_MOD_NAME, "gb_%lld_", (long long)mod_id);
    if (n < 0) n = 0;
    int last_us = 1;
    for (const char *c = name ? name : ""; *c && n < 48; c++) {
        char ch = *c;
        int keep = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-';
        if (keep) out[n++] = ch, last_us = 0;
        else if (!last_us) out[n++] = '_', last_us = 1;
    }
    while (n > 0 && out[n - 1] == '_') n--;
    out[n] = 0;
}

// ---- removing a folder: links are unlinked, never followed
typedef struct { char path[PLAT_PATH_MAX * 2]; int ok; } RmCtx;

static int rm_tree(const char *path);

static int rm_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    RmCtx *c = ctx;
    char sub[PLAT_PATH_MAX * 2];
    if (snprintf(sub, sizeof sub, "%s/%s", c->path, name) >= (int)sizeof sub) {
        c->ok = 0;
        return 1;
    }
    if (kind == PLAT_FS_DIR) c->ok &= rm_tree(sub);
    else c->ok &= plat_fs_unlink(sub) == PLAT_FS_OK;
    return 1;
}

static int rm_tree(const char *path) {
    int kind = plat_fs_kind(path);
    if (kind == PLAT_FS_MISSING) return 1;
    if (kind != PLAT_FS_DIR) return plat_fs_unlink(path) == PLAT_FS_OK;
    RmCtx c;
    snprintf(c.path, sizeof c.path, "%s", path);
    c.ok = 1;
    plat_fs_list(path, rm_cb, &c);
    return plat_fs_rmdir(path) == PLAT_FS_OK && c.ok;
}

static int folder_ok(const char *folder) {
    return folder && *folder && folder[0] != '.' && !strchr(folder, '/') && !strchr(folder, '\\') &&
           !strchr(folder, ':') && strlen(folder) < GB_MOD_NAME;
}

int gb_install_remove(const char *mods_dir, const char *folder) {
    if (!folder_ok(folder)) return 0;
    char path[PLAT_PATH_MAX * 2];
    if (snprintf(path, sizeof path, "%s/%s", mods_dir, folder) >= (int)sizeof path) return 0;
    if (plat_fs_kind(path) == PLAT_FS_LINK) return plat_fs_unlink(path) == PLAT_FS_OK;   // the link, not its target
    return rm_tree(path);
}

void gb_install_merged_stale(const char *mods_dir) {
    char path[PLAT_PATH_MAX * 2];
    snprintf(path, sizeof path, "%s/.merged/romfs/manifest.tsv", mods_dir);
    if (plat_fs_kind(path) == PLAT_FS_FILE) plat_fs_unlink(path);
    snprintf(path, sizeof path, "%s/.merged/state.json", mods_dir);
    if (plat_fs_kind(path) == PLAT_FS_FILE) plat_fs_unlink(path);
}

// ---- install
typedef struct {
    const GbInstallEnv *env;
    Buf manifest;
    uint32_t files;
} FileCtx;

static int on_file(void *ctx, const char *rel, uint64_t size, const char sha[65]) {
    FileCtx *c = ctx;
    char orig[65] = "-", line[192];   // tab, size, two 64-digit hashes, newline
    if (c->env->orig_sha && !c->env->orig_sha(rel, orig)) snprintf(orig, sizeof orig, "-");
    puts_(&c->manifest, rel);
    snprintf(line, sizeof line, "\t%llu\t%s\t%s\n", (unsigned long long)size, sha, orig);
    puts_(&c->manifest, line);
    c->files++;
    return c->manifest.ok;
}

static void on_progress(void *ctx, uint64_t done, uint64_t total) {
    FileCtx *c = ctx;
    if (c->env->progress) c->env->progress(c->env->ctx, done, total);
}

static int write_buf(const char *path, const Buf *b) { return b->ok && plat_file_write_atomic(path, b->buf, b->len); }

static const char *compat_name(int compat) {
    switch (compat) {
    case GB_COMPAT_ROMFS: return "romfs";
    case GB_COMPAT_MIXED: return "mixed";
    case GB_COMPAT_CODE: return "code";
    case GB_COMPAT_PLUGIN: return "plugin";
    default: return "empty";
    }
}

static int compat_of(const char *name) {
    static const char *const names[] = {"romfs", "mixed", "code", "plugin", "empty"};
    for (int i = 0; i < 5; i++)
        if (!strcmp(name, names[i])) return i;
    return GB_COMPAT_ROMFS;
}

int gb_install_zip(const GbInstallEnv *env, const char *zip, const GbInstallMeta *meta, int variant,
                   GbInstallResult *res) {
    memset(res, 0, sizeof *res);
    GbZip z;
    int rc = gb_zip_open(&z, zip, res->why, sizeof res->why);
    if (rc != GB_ZIP_OK) return res->rc = rc;
    GbZipRoot roots[GB_ZIP_ROOTS];
    int n = gb_zip_layout(&z, roots, GB_ZIP_ROOTS);
    FileCtx fc = {env, {NULL, 0, 0, 1}, 0};
    char staging[PLAT_PATH_MAX * 2] = "", dest[PLAT_PATH_MAX * 2], trash[PLAT_PATH_MAX * 2] = "";
    if (!n) {
        res->compat = gb_zip_compat(&z, NULL);
        rc = res->compat == GB_COMPAT_CODE ? GB_INST_INCOMPATIBLE : GB_ZIP_ERR_LAYOUT;
        snprintf(res->why, sizeof res->why, "%s", rc == GB_INST_INCOMPATIBLE ? "code patches only" : "no mod inside");
        goto done;
    }
    for (int i = 0; i < n; i++) {
        // shown to the player: "Light Optimizations", not ".../atmosphere/contents/0400C3F00006E000"
        snprintf(res->variants[i], sizeof res->variants[i], "%s", roots[i].prefix[0] ? roots[i].prefix : "/");
        char *at = strstr(res->variants[i], "atmosphere/contents/");
        if (at && at > res->variants[i] && at[-1] == '/') at[-1] = 0;
        else if (at == res->variants[i]) snprintf(res->variants[i], sizeof res->variants[i], "/");
        res->variant_compat[i] = gb_zip_compat(&z, &roots[i]);
    }
    res->nvariants = n;
    if (variant < 0 && n > 1) {
        rc = GB_INST_VARIANTS;
        snprintf(res->why, sizeof res->why, "%d mods in the archive", n);
        goto done;
    }
    if (variant < 0) variant = 0;
    if (variant >= n) {
        rc = GB_ZIP_ERR_LAYOUT;
        snprintf(res->why, sizeof res->why, "no variant %d", variant);
        goto done;
    }
    const GbZipRoot *r = &roots[variant];
    res->compat = gb_zip_compat(&z, r);
    if (res->compat != GB_COMPAT_ROMFS && res->compat != GB_COMPAT_MIXED) {
        rc = GB_INST_INCOMPATIBLE;
        snprintf(res->why, sizeof res->why, "the mod holds %s, no RomFS files", compat_name(res->compat));
        goto done;
    }
    gb_install_folder(meta->mod_id, meta->name, res->folder);
    char romfs[PLAT_PATH_MAX * 2 + 8];
    snprintf(staging, sizeof staging, "%s/.gb-staging/%s", env->mods_dir, res->folder);
    snprintf(dest, sizeof dest, "%s/%s", env->mods_dir, res->folder);
    snprintf(romfs, sizeof romfs, "%s/romfs", staging);
    rm_tree(staging);   // a run that stopped half-way left it
    plat_file_mkdir_p(romfs);
    if (!plat_dir_exists(romfs)) {
        rc = GB_INST_DISK;
        snprintf(res->why, sizeof res->why, "cannot make %s", romfs);
        goto done;
    }
    rc = gb_zip_extract_romfs(&z, r, romfs, on_file, on_progress, &fc, env->cancel, res->why, sizeof res->why);
    if (rc != GB_ZIP_OK) goto done;
    res->files = fc.files;
    {
        char path[PLAT_PATH_MAX * 2 + 32];
        snprintf(path, sizeof path, "%s/manifest.tsv", romfs);
        int ok = write_buf(path, &fc.manifest);
        // mod.json as tools/mod/import.py writes it, so the start screen's Mods page shows the mod
        Buf j = {NULL, 0, 0, 1};
        char num[64];
        puts_(&j, "{\n  \"name\": ");
        put_json_str(&j, res->folder);
        puts_(&j, ",\n  \"title\": ");
        put_json_str(&j, meta->name[0] ? meta->name : res->folder);
        snprintf(num, sizeof num, ",\n  \"has_romfs\": true,\n  \"romfs_files\": %u,\n", fc.files);
        puts_(&j, num);
        puts_(&j, "  \"has_exefs\": false,\n  \"has_plugin\": false,\n  \"exefs_builds\": [],\n"
                  "  \"exefs_match\": true,\n  \"switches\": {},\n  \"warnings\": []\n}\n");
        snprintf(path, sizeof path, "%s/mod.json", staging);
        ok = ok && write_buf(path, &j);
        free(j.buf);
        // gb_meta.json: where it came from
        Buf g = {NULL, 0, 0, 1};
        snprintf(num, sizeof num, "{\n  \"id\": %lld,\n  \"file_id\": %lld,\n  \"name\": ", (long long)meta->mod_id,
                 (long long)meta->file_id);
        puts_(&g, num);
        put_json_str(&g, meta->name);
        puts_(&g, ",\n  \"author\": ");
        put_json_str(&g, meta->author);
        puts_(&g, ",\n  \"version\": ");
        put_json_str(&g, meta->version);
        puts_(&g, ",\n  \"file\": ");
        put_json_str(&g, meta->file_name);
        puts_(&g, ",\n  \"variant\": ");
        put_json_str(&g, res->variants[variant]);
        snprintf(num, sizeof num, ",\n  \"installed\": %lld,\n  \"compat\": ", (long long)time(NULL));
        puts_(&g, num);
        put_json_str(&g, compat_name(res->compat));
        puts_(&g, "\n}\n");
        snprintf(path, sizeof path, "%s/gb_meta.json", staging);
        ok = ok && write_buf(path, &g);
        free(g.buf);
        if (!ok) {
            rc = GB_INST_DISK;
            snprintf(res->why, sizeof res->why, "cannot write the mod's manifest");
            goto done;
        }
    }
    // swap it in: the old copy aside, the new one in, the old one deleted
    if (plat_fs_kind(dest) != PLAT_FS_MISSING) {
        char dir[PLAT_PATH_MAX * 2];
        snprintf(dir, sizeof dir, "%s/.gb-trash", env->mods_dir);
        plat_file_mkdir_p(dir);
        snprintf(trash, sizeof trash, "%s/%s.%llu", dir, res->folder, (unsigned long long)plat_now_ns());
        if (plat_fs_rename(dest, trash, 1) != PLAT_FS_OK) {
            trash[0] = 0;
            rc = GB_INST_DISK;
            snprintf(res->why, sizeof res->why, "cannot move the installed copy aside");
            goto done;
        }
    }
    if (plat_fs_rename(staging, dest, 1) != PLAT_FS_OK) {
        if (trash[0]) plat_fs_rename(trash, dest, 1);
        trash[0] = 0;
        rc = GB_INST_DISK;
        snprintf(res->why, sizeof res->why, "cannot move the mod into mods/");
        goto done;
    }
    staging[0] = 0;
    char dir[PLAT_PATH_MAX * 2];
    snprintf(dir, sizeof dir, "%s/.gb-staging", env->mods_dir);
    plat_fs_rmdir(dir);   // gone once empty (another install's folder keeps it)
    rc = GB_INST_OK;
done:
    if (staging[0]) rm_tree(staging);
    if (trash[0]) {
        rm_tree(trash);
        char dir[PLAT_PATH_MAX * 2];
        snprintf(dir, sizeof dir, "%s/.gb-trash", env->mods_dir);
        plat_fs_rmdir(dir);
    }
    free(fc.manifest.buf);
    gb_zip_close(&z);
    return res->rc = rc;
}

// ---- the installed mods
typedef struct {
    const char *mods_dir;
    GbInstalled *out;
    int n, max;
} ScanCtx;

static void read_meta(const char *dir, GbInstalled *m) {
    char path[PLAT_PATH_MAX * 2 + 32];
    uint64_t size = 0;
    snprintf(path, sizeof path, "%s/gb_meta.json", dir);
    char *text = (char *)plat_file_read(path, &size);
    GbJson j;
    if (text && size < (1u << 20) && gb_json_parse(&j, text, (size_t)size, 0)) {
        m->gb_id = gb_json_int(&j, gb_json_get(&j, 0, "id"), 0);
        gb_json_str(&j, gb_json_get(&j, 0, "name"), m->title, sizeof m->title);
        gb_json_str(&j, gb_json_get(&j, 0, "author"), m->author, sizeof m->author);
        gb_json_str(&j, gb_json_get(&j, 0, "version"), m->version, sizeof m->version);
        char c[16];
        if (gb_json_str(&j, gb_json_get(&j, 0, "compat"), c, sizeof c)) m->compat = compat_of(c);
        gb_json_free(&j);
    }
    free(text);
    snprintf(path, sizeof path, "%s/mod.json", dir);
    text = (char *)plat_file_read(path, &size);
    if (text && size < (1u << 20) && gb_json_parse(&j, text, (size_t)size, 0)) {
        if (!m->title[0]) gb_json_str(&j, gb_json_get(&j, 0, "title"), m->title, sizeof m->title);
        m->has_code = gb_json_bool(&j, gb_json_get(&j, 0, "has_exefs"), 0) ||
                      gb_json_bool(&j, gb_json_get(&j, 0, "has_plugin"), 0);
        gb_json_free(&j);
    }
    free(text);
    snprintf(path, sizeof path, "%s/romfs/manifest.tsv", dir);
    m->has_romfs = plat_fs_kind(path) == PLAT_FS_FILE;
    if (!m->title[0]) snprintf(m->title, sizeof m->title, "%s", m->folder);
    if (!m->gb_id && m->has_code) m->compat = m->has_romfs ? GB_COMPAT_MIXED : GB_COMPAT_CODE;
}

static int scan_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    ScanCtx *c = ctx;
    if (name[0] == '.' || kind != PLAT_FS_DIR || strlen(name) >= GB_MOD_NAME || c->n >= c->max) return 1;
    GbInstalled *m = &c->out[c->n];
    memset(m, 0, sizeof *m);
    snprintf(m->folder, sizeof m->folder, "%s", name);
    char dir[PLAT_PATH_MAX * 2];
    if (snprintf(dir, sizeof dir, "%s/%s", c->mods_dir, name) >= (int)sizeof dir) return 1;
    read_meta(dir, m);
    c->n++;
    return 1;
}

static int by_folder(const void *a, const void *b) {
    return strcmp(((const GbInstalled *)a)->folder, ((const GbInstalled *)b)->folder);
}

int gb_install_scan(const char *mods_dir, GbInstalled *out, int max) {
    ScanCtx c = {mods_dir, out, 0, max};
    if (plat_dir_exists(mods_dir)) plat_fs_list(mods_dir, scan_cb, &c);
    qsort(out, (size_t)c.n, sizeof *out, by_folder);
    return c.n;
}
