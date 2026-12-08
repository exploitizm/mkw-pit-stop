// A mod's zip as GameBanana has it (gb_zip.c): the central directory read and every name checked before anything is
// written, the mod's layout found the way tools/mod/import.py finds it, and its RomFS part unpacked into a folder.
//
// Layout: a mod root is the folder that holds romfs/, exefs/ or plugin/ (any letter case, at any depth, also
// atmosphere/contents/<title id>/), or, for a bare RomFS mod, the folder that holds the game's own top-level RomFS
// folders (System/, UI/, Course/... none of the others). Several roots are several mods in one archive (variants):
// the caller picks one. Only the root's RomFS files are unpacked: exefs/ code patches and plugin/ libraries do not
// run in this runtime's Pit Stop installs (the start screen's import handles them on PC), so a root with only those is
// flagged instead of installed.
//
// Safety: names with "..", "." or ":" components, absolute names, control characters, symbolic links and encrypted
// entries refuse the whole archive; backslashes count as separators, so "..\\..\\x" is refused too. At most
// GB_ZIP_MAX_FILES entries and GB_ZIP_MAX_BYTES unpacked (import.py's limits), and each deflated entry at most
// GB_ZIP_MAX_ENTRY (it is inflated in memory). Two unpacked names differing only in letter case refuse the archive
// (on a case-insensitive disk one would overwrite the other under the manifest's feet).
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GB_ZIP_MAX_FILES 50000u
#define GB_ZIP_MAX_BYTES (4ull << 30)
#define GB_ZIP_MAX_ENTRY (512ull << 20)
enum { GB_ZIP_NAME_MAX = 512, GB_ZIP_ROOTS = 8 };

enum {
    GB_ZIP_OK,
    GB_ZIP_ERR_IO,        // the archive could not be read, or a file not written
    GB_ZIP_ERR_FORMAT,    // not a zip, or a damaged one (bad CRC too)
    GB_ZIP_ERR_UNSAFE,    // a name or entry that could write outside the mod's folder
    GB_ZIP_ERR_BIG,       // over the limits (also zip64 archives, which no mod needs)
    GB_ZIP_ERR_METHOD,    // encrypted, or compressed other than stored / deflate
    GB_ZIP_ERR_LAYOUT,    // nothing installable inside
    GB_ZIP_ERR_CANCEL,
};

// What a mod root holds, and what that means for this runtime.
enum {
    GB_COMPAT_ROMFS,      // RomFS files only: installs and loads
    GB_COMPAT_MIXED,      // RomFS and code patches: only the RomFS part loads
    GB_COMPAT_CODE,       // code patches (exefs/, .ips, .pchtxt, .nso, .nro, subsdk) and no RomFS: not installable
    GB_COMPAT_PLUGIN,     // only a plugin/ folder of native libraries: not installable from Pit Stop
    GB_COMPAT_EMPTY,      // nothing a mod is made of
};

typedef struct {
    char name[GB_ZIP_NAME_MAX];   // '/'-separated, checked
    uint32_t crc;
    uint64_t csize, usize, local;
    uint16_t method, flags;
} GbZipEntry;

typedef struct {
    char prefix[256];   // the root folder inside the archive, "" for the archive's top
    int bare;           // the RomFS files sit right under prefix (no romfs/ folder)
    uint32_t romfs_files, exefs_files, plugin_files, code_files;
    uint64_t romfs_bytes;
} GbZipRoot;

typedef struct PlatFile PlatFile;
typedef struct {
    PlatFile *f;
    uint64_t size;
    GbZipEntry *e;
    uint32_t n;
    uint32_t loose_code;   // code files outside any root
} GbZip;

// Opens path and checks every entry. GB_ZIP_OK, or the reason with a detail for the log in why.
int gb_zip_open(GbZip *z, const char *path, char *why, size_t why_cap);
void gb_zip_close(GbZip *z);

// The archive's mod roots (at most max), shallowest first. 0: none.
int gb_zip_layout(const GbZip *z, GbZipRoot *roots, int max);
int gb_zip_compat(const GbZip *z, const GbZipRoot *r);

// Called once per unpacked file with its path relative to the RomFS, its size and SHA-256 (hex); returns 0 to stop.
typedef int (*GbZipFileFn)(void *ctx, const char *rel, uint64_t size, const char sha_hex[65]);
typedef void (*GbZipProgressFn)(void *ctx, uint64_t done, uint64_t total);
// Unpacks root r's RomFS files under dest (dest/<rel>, folders made as needed; dest must exist and be empty, made by
// the caller). cancel: polled between and inside entries. GB_ZIP_OK or the reason in why.
int gb_zip_extract_romfs(const GbZip *z, const GbZipRoot *r, const char *dest, GbZipFileFn on_file,
                         GbZipProgressFn progress, void *ctx, const volatile int *cancel, char *why, size_t why_cap);

// The checks gb_zip_open applies to a name, for tests: 1 when the (already '/'-normalised) name is safe.
int gb_zip_name_safe(const char *name);

#ifdef __cplusplus
}
#endif
