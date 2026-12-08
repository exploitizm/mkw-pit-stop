// A player's saves as zips in <game>/backups (save_backup.c): made, listed, checked, deleted, and one restored at the
// next start. The same archives as tools/prepare/saves.py (the start screen's Tools page): <player>-YYYYMMDD-HHMMSS.zip
// (-1, -2... when the name is taken), so a zip made here opens in any archiver and one made on a PC restores here.
// Pit Stop's Save Backups page (ui/menu/pit_saves.cpp) calls these on a worker thread of its own; main.c calls
// save_backup_apply_pending before the game starts, so nothing here runs on the game's or the replay's threads.
//
// Writing: stored (method 0) entries with CRC-32, into <name>.zip.part, read back and checked whole, then renamed to
// <name>.zip (never replacing): a backup is whole or absent. The caller's quiet() says no save is being written; it is
// asked before the walk and again before the rename, and a change in between throws the copy away (SB_ERR_BUSY).
//
// Reading: stored and deflated (method 8, what saves.py writes) entries; inflate is stb_image's zlib decoder
// (runtime/third_party/stb, MIT or public domain). An archive is refused whole, before anything is written, for a bad
// CRC or size, a truncated or damaged directory, zip64, encryption, another method, a symbolic link, or a name with
// "..", ".", an empty part, "\\", ":", a leading "/", control or Windows-reserved characters, or two names that differ
// only in letter case.
//
// What a backup holds: every regular file under the player's folder but players/ (the other players' folders, under
// the first player's), instance.lock (the running game's lock), temp/ (emptied at every start) and save-tx/work (the
// working copy, deleted at every start). Links are never followed. Restoring leaves players/ and instance.lock alone
// and skips such entries in a saves.py zip.
//
// Restore (save_backup_stage_restore, then save_backup_apply_pending at the next start, before fs_host mounts the
// save): the game keeps its save in memory and writes it back, so a running game's folder is never overwritten. At the
// start, with T the player's folder:
//   1. the archive is checked again;
//   2. T is backed up as pre-restore-YYYYMMDD-HHMMSS.zip (the restore can be undone the same way);
//   3. the archive is unpacked into T.restoring/ and every file read back against its CRC-32;
//   4. T's entries move into T.old/ (renames), the marker T.old/.mkw-restore-phase-b is written, and T.restoring/'s
//      entries move into T; T.old/ is renamed T.discard/ and deleted; .pending-restore and the result are written.
// Any failure before the marker moves T's entries back and leaves T as it was; a start interrupted before the marker
// rolls back the same way, one interrupted after it finishes the moves. Whatever happens, .pending-restore is cleared
// and <backups>/.last-restore says what happened ("ok <name>" or "failed <name>: <why>"), for Pit Stop and the log.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAVE_BACKUP_NAME_MAX 128
#define SAVE_BACKUP_MAX_FILES 20000u
#define SAVE_BACKUP_MAX_ENTRY (256ull << 20)   // an entry is held whole in memory to check and inflate it
#define SAVE_BACKUP_MAX_BYTES (3ull << 30)     // a plain zip's offsets end at 4 GiB; a save is a few MiB
#define SAVE_BACKUP_PENDING ".pending-restore"
#define SAVE_BACKUP_RESULT ".last-restore"
#define SAVE_BACKUP_AUTO_LABEL "pre-restore"

enum {
    SB_OK,
    SB_ERR_IO,         // a file could not be read or written
    SB_ERR_FORMAT,     // not a zip, or a damaged one (a bad CRC or size too)
    SB_ERR_UNSAFE,     // a name or entry that could write outside the folder, or a link
    SB_ERR_BIG,        // over the limits above (zip64 too)
    SB_ERR_METHOD,     // encrypted, or compressed other than stored / deflated
    SB_ERR_NAME,       // not a single-segment .zip name
    SB_ERR_MISSING,    // the backup is not there
    SB_ERR_NOPROFILE,  // the player's folder is not there
    SB_ERR_BUSY,       // a save is being written: try again in a moment
    SB_ERR_STAGED,     // the backup is staged for restore (delete: cancel the restore first)
};

typedef struct {
    char name[SAVE_BACKUP_NAME_MAX];
    char date[20];         // "YYYY-MM-DD HH:MM:SS" from the name; "" when the name carries none
    int64_t stamp;         // YYYYMMDDhhmmss as a number for sorting; 0 when the name carries none
    uint64_t size;         // bytes of the zip
    uint32_t files;        // entries in its central directory (0 when unreadable)
    int readable;          // its end record was found
    int automatic;         // a pre-restore- snapshot
} SaveBackupInfo;

// 1 while no save is being written (fs_save_busy == 0 and nothing changed since the first call of this backup).
typedef int (*SaveBackupQuietFn)(void *ctx);

// Backs up profile_dir into backups_dir (made when missing) as <label>-YYYYMMDD-HHMMSS.zip; label cleaned as saves.py
// cleans the player's name ("player" when nothing is left). quiet may be NULL (at the start, nothing writes). The
// zip's name, file count and size into the outputs (each may be NULL).
int save_backup_create(const char *profile_dir, const char *backups_dir, const char *label, SaveBackupQuietFn quiet,
                       void *ctx, char *name_out, size_t name_cap, uint32_t *files, uint64_t *bytes, char *why,
                       size_t why_cap);
// The *.zip files of backups_dir, newest first, at most max into out. Returns how many were written; *total and
// *total_bytes (may be NULL) count all of them.
int save_backup_list(const char *backups_dir, SaveBackupInfo *out, int max, int *total, uint64_t *total_bytes);
// Checks one backup whole (every entry inflated and its CRC compared). files / bytes: its file count and unpacked size.
int save_backup_verify(const char *backups_dir, const char *name, uint32_t *files, uint64_t *bytes, char *why,
                       size_t why_cap);
// Checks the backup whole, then writes .pending-restore (atomically) naming it and the player: "" the first player,
// else the number of its folder under players/.
int save_backup_stage_restore(const char *backups_dir, const char *name, const char *player_id, char *why,
                              size_t why_cap);
// 1 when a restore is staged, with its backup's name and player; 0 when none (or the file is unreadable / unsafe).
int save_backup_pending(const char *backups_dir, char *name, size_t name_cap, char *player_id, size_t id_cap);
int save_backup_cancel_restore(const char *backups_dir);   // SB_OK also when nothing was staged
// The start's restore (steps above); *restored = 1 when the player's folder now holds the backup. SB_OK also when
// nothing is staged. profile_base: the first player's folder (main.c's cfg.profile_base).
int save_backup_apply_pending(const char *profile_base, const char *backups_dir, int *restored, char *why,
                              size_t why_cap);
// <backups>/.last-restore's line into out; 0 when there is none.
int save_backup_last_result(const char *backups_dir, char *out, size_t cap);
void save_backup_clear_result(const char *backups_dir);
// Deletes one backup: a single-segment *.zip in backups_dir; SB_ERR_STAGED when it is staged for restore.
int save_backup_delete(const char *backups_dir, const char *name, char *why, size_t why_cap);

int save_backup_name_ok(const char *name);     // 1: a single-segment "*.zip" name, not hidden
int save_backup_entry_safe(const char *name);  // 1: an archive entry name restore would accept
const char *save_backup_error(int code);       // English, for the log and the page's details

#ifdef __cplusplus
}
#endif
