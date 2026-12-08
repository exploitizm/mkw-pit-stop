// GameBanana's public apiv11 for Mario Kart World (game 22152), as the start screen's tools/mod/gamebanana.py uses it:
// the URLs of a listing, a search and a mod's page, and their answers parsed into fixed structs. No I/O here: the
// worker (gb_worker.c) fetches, these functions build and read. Fields parsed (checked against the live API on
// 08/12/2026):
//   Mod/Index and Util/Search/Results: _aRecords[] {_idRow, _sModelName, _sName, _aSubmitter._sName,
//     _aRootCategory._sName, _nLikeCount, _nViewCount, _tsDateAdded, _sVersion, _sInitialVisibility,
//     _bHasContentRatings, _aPreviewMedia._aImages[0]{_sBaseUrl,_sFile220|_sFile}}, _aMetadata{_nRecordCount,_nPerpage}
//   Mod/<id>/ProfilePage: _idRow, _sName, _aGame._idRow (must be 22152), _aSubmitter._sName, _aCategory._sName,
//     _sVersion, _tsDateModified, _sText (HTML), _sLicense (HTML), _sProfileUrl, _nDownloadCount, _nLikeCount,
//     _sInitialVisibility, _aContentRatings{...}, _aFiles[] {_idRow, _sFile, _nFilesize, _sDownloadUrl,
//     _sMd5Checksum, _sAvResult, _sDescription}
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GB_GAME_ID 22152
#define GB_API "https://gamebanana.com/apiv11"
#define GB_USER_AGENT "mkw-recomp (+https://github.com/adriadam10/mkw-recomp)"
#define GB_USER_AGENT_W L"mkw-recomp (+https://github.com/adriadam10/mkw-recomp)"
enum { GB_PER_PAGE = 20, GB_FILES_MAX = 16, GB_TEXT_MAX = 1600 };
enum { GB_SORT_DOWNLOADS, GB_SORT_NEW, GB_SORT_LIKES, GB_SORT_COUNT };

typedef struct {
    int64_t id;
    char name[128], author[64], category[64], version[32];
    int64_t likes, views, date;
    char thumb[256];   // a 220-pixel preview on images.gamebanana.com, "" none
    int rated;         // GameBanana marks the mod with content ratings
    char vis[8];       // show, warn or hide
} GbModRow;

typedef struct {
    GbModRow rows[GB_PER_PAGE];
    int n;
    int page, pages;   // this page (1-based) and how many the query has
    int64_t total;     // mods the query has
} GbList;

// An archive the browser can unpack: zip; rar and 7z are named so the page can say so instead of failing later.
enum { GB_ARCH_ZIP, GB_ARCH_RAR, GB_ARCH_7Z, GB_ARCH_OTHER };

typedef struct {
    int64_t id;
    char name[128];
    int64_t size;
    char md5[33];       // lowercase hex, "" when GameBanana gives none
    char scan[16];      // GameBanana's virus scan: "clean" is the only one installed
    char url[256];
    char note[200];
    int archive;        // GB_ARCH_*
} GbFile;

typedef struct {
    int64_t id;
    char name[128], author[64], category[64], version[32], license[96], url[160], vis[8], ratings[128];
    int64_t updated, downloads, likes;
    char text[GB_TEXT_MAX];   // the description as plain text
    GbFile files[GB_FILES_MAX];
    int nfiles;
} GbMod;

// The URLs (1 when they fit cap). page is 1-based; query is UTF-8 and percent-encoded here.
int gb_api_list_url(char *out, size_t cap, int sort, int page);
int gb_api_search_url(char *out, size_t cap, const char *query, int page);
int gb_api_profile_url(char *out, size_t cap, int64_t id);
// 1 when url is https and on GameBanana's own hosts: gamebanana.com or a host under it (images., files., the
// filecacheNN. a download is redirected to). No user, no port.
int gb_api_url_allowed(const char *url);

// The answers. 1 on success; 0 with a short English reason in why (for the log) on a damaged answer, or a mod that is
// not this game's.
int gb_api_parse_list(const char *json, size_t n, int page, GbList *out, char *why, size_t why_cap);
int gb_api_parse_profile(const char *json, size_t n, GbMod *out, char *why, size_t why_cap);

// HTML to plain text: tags dropped, <br>/<p>/<li> as line breaks, the usual entities decoded, runs of blank lines
// and spaces folded. Writes at most cap bytes with the NUL; returns the length.
size_t gb_api_plain(const char *html, char *out, size_t cap);
// A file name's archive kind by its extension.
int gb_api_archive_kind(const char *name);

#ifdef __cplusplus
}
#endif
