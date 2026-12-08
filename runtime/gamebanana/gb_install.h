// A downloaded mod zip installed into <game>/mods (gb_install.c), and the installed mods listed and removed.
//
// An install unpacks the chosen mod root's RomFS files into <game>/mods/.gb-staging/<folder>/romfs, writes the
// romfs/manifest.tsv the overlay loader checks (sdk/fs/romfs.c: each file's size and SHA-256, and the SHA-256 of the
// game's own file it replaces or "-" for an added one), a mod.json the start screen's Mods page reads (as
// tools/mod/import.py writes it) and gb_meta.json (GameBanana's id, file, version and when it was installed), then
// renames the folder into <game>/mods/gb_<id>_<name>. A mod installed again is swapped in the same way: the old folder
// is moved aside first and deleted only once the new one is in place. Nothing outside <game>/mods is written.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "gb_modlist.h"
#include "gb_zip.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    GB_INST_OK = 0,
    // 1..7: gb_zip.h's GB_ZIP_ERR_*
    GB_INST_VARIANTS = 20,     // several mods in the archive: pass one of res->variants
    GB_INST_INCOMPATIBLE,      // the root holds no RomFS files (res->compat says what it holds)
    GB_INST_DISK,              // the folders could not be made or renamed
};

typedef struct {
    const char *mods_dir;                                 // <game>/mods
    int (*orig_sha)(const char *rel, char hex[65]);       // the game's own file's SHA-256, 0 when it has none
    const volatile int *cancel;
    void (*progress)(void *ctx, uint64_t done, uint64_t total);
    void *ctx;
} GbInstallEnv;

typedef struct {
    int64_t mod_id, file_id;
    char name[128], author[64], version[32], file_name[128];
} GbInstallMeta;

typedef struct {
    int rc;
    int compat;                              // GB_COMPAT_* of the installed (or refused) root
    char folder[GB_MOD_NAME];                // the installed folder's name (what MKW_MODS lists)
    uint32_t files;
    int nvariants;
    char variants[GB_ZIP_ROOTS][128];        // GB_INST_VARIANTS: each root's folder inside the archive
    int variant_compat[GB_ZIP_ROOTS];
    char why[256];                           // the detail for the log
} GbInstallResult;

// variant: the root to install, or -1 to let a one-mod archive install and stop with GB_INST_VARIANTS otherwise.
int gb_install_zip(const GbInstallEnv *env, const char *zip, const GbInstallMeta *meta, int variant,
                   GbInstallResult *res);

// The installed folder's name for a GameBanana mod: gb_<id>_<name with only letters, digits, '-' and '_'>, under 64.
void gb_install_folder(int64_t mod_id, const char *name, char out[GB_MOD_NAME]);

typedef struct {
    char folder[GB_MOD_NAME];
    char title[128], author[64], version[32];
    int64_t gb_id;      // 0: not installed from GameBanana (by hand, or by the start screen)
    int compat;         // GB_COMPAT_*, as installed
    int has_romfs;      // romfs/manifest.tsv is there (the overlay loader reads it)
    int has_code;       // mod.json says exefs/ or plugin/ (the start screen's import)
} GbInstalled;
// Every mod folder of mods_dir (dot folders skipped), by folder name. Returns how many (at most max).
int gb_install_scan(const char *mods_dir, GbInstalled *out, int max);
// Deletes mods_dir/<folder> (never a link's target). 1 when it is gone.
int gb_install_remove(const char *mods_dir, const char *folder);
// The start screen's merge of shared archives (mods/.merged, tools/mod/merge.py) is for one MKW_MODS list: after
// Pit Stop changes the list, its manifest is removed so a stale merge never loads (the start screen merges again).
void gb_install_merged_stale(const char *mods_dir);

#ifdef __cplusplus
}
#endif
