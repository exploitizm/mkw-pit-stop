// The GameBanana browser's worker (gb_worker.c): every request, download, unpack and delete of the Pit Stop page runs
// here, on one thread below normal priority, never on the game's, the replay's or the present path's threads. The
// thread starts on the first request and exits after GB_WORKER_IDLE_S without one (freeing the HTTP pools with it),
// so a game whose player never opens the page has no thread, socket or buffer of it. The page polls a snapshot each
// frame (gb_worker_view), which only copies under a lock.
//
// GameBanana is asked politely, as tools/mod/gamebanana.py does: answers kept 10 minutes, at most 60 requests a
// minute (the worker waits rather than exceed it).
#pragma once
#include <stdint.h>

#include "gb_api.h"
#include "gb_install.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { GB_WORKER_IDLE_S = 120 };
#define GB_DOWNLOAD_MAX (2ull << 30)

enum { GB_ST_IDLE, GB_ST_BUSY, GB_ST_DONE, GB_ST_ERROR };
enum { GB_PHASE_DOWNLOAD, GB_PHASE_EXTRACT };

typedef struct {
    // the listing or search last asked for
    int list_state;
    GbList list;
    int list_sort, list_page;
    char list_query[128];
    char list_err[160];
    // a mod's page
    int detail_state;
    int64_t detail_id;
    GbMod detail;
    char detail_err[160];
    // an install (download, then unpack)
    int inst_state, inst_phase;
    int64_t inst_mod_id, inst_file_id;
    uint64_t inst_done;
    int64_t inst_total;       // -1 unknown
    GbInstallResult inst;     // inst.rc and inst.why on an error; GB_INST_VARIANTS lists the choices
    char inst_err[256];
    // a delete
    int remove_state;
    char remove_folder[GB_MOD_NAME];
    // bumped whenever a mod folder was added or removed: the installed list is read again
    uint32_t mods_gen;
    int running;              // the thread exists
} GbWorkerView;

void gb_worker_list(int sort, int page, const char *query);   // query NULL or "": the game's listing by sort
void gb_worker_detail(int64_t mod_id);
// Downloads mod's file file_index into <game>/mods/.downloads and installs it (variant -1: the only root, else stop
// with GB_INST_VARIANTS). A second call with the same file and a variant reuses the downloaded zip.
void gb_worker_install(const GbMod *mod, int file_index, int variant);
void gb_worker_remove(const char *folder);
void gb_worker_cancel(void);   // the running install stops at its next check
void gb_worker_view(GbWorkerView *out);
// Forgets finished results (the page closed); a running job goes on.
void gb_worker_reset(void);

// <game>/mods (cfg_game_dir's).
void gb_worker_mods_dir(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
