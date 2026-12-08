// Pit Stop's Save Backups page (pit_saves.h). Every disk access (the zip written and read back, the list with each
// zip's directory, an archive checked before it is staged, a delete) is a job on a thread of its own, started for that
// job and gone after it: one at a time, never on the game's, the replay's or the present thread. This file draws a
// snapshot of the job's state every frame and turns the player's input into jobs.
//
// A restore is never done while the game runs (it keeps its save in memory and would write it back): the page stages
// it (save_backup_stage_restore) and the next start applies it before the save is mounted (core/boot/boot.c).
#include "ui/menu/pit_saves.h"

#include "imgui.h"
#include "ui/menu/option_rows.h"

extern "C" {
#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "platform/platform.h"
#include "players.h"
#include "save_backup.h"
#include "ui/menu/menu.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

#include <stdio.h>
#include <string.h>

namespace {

enum class Scr { Hub, Actions, ConfirmRestore, ConfirmDelete };
enum { STACK = 4, LIST_MAX = 64 };
enum Job { JOB_NONE, JOB_LIST, JOB_CREATE, JOB_STAGE, JOB_DELETE, JOB_CANCEL };

struct Screen {
    Scr kind;
    OptPitPage rows;
};

// What the worker shares with the page, under lock.
struct Shared {
    PlatMutex lock;
    bool running;         // a job's thread is alive
    Job job;              // the job it runs (JOB_NONE when none)
    char arg[SAVE_BACKUP_NAME_MAX];
    uint32_t list_gen;    // grows when the list below changes
    SaveBackupInfo list[LIST_MAX];
    int nlist, total;
    uint64_t total_bytes;
    char pending[SAVE_BACKUP_NAME_MAX], last[600];
    bool has_pending;
    char player[PLAYER_NAME_BYTES];   // the playing player's name (nickname.txt), read by the worker
};
Shared W;

struct State {
    Screen stack[STACK];
    int depth;
    char selected[SAVE_BACKUP_NAME_MAX];
    // the page's copy of the shared state, taken every frame
    bool busy;
    Job busy_job;
    SaveBackupInfo list[LIST_MAX];
    int nlist, total;
    uint64_t total_bytes;
    char pending[SAVE_BACKUP_NAME_MAX], last[600];
    bool has_pending;
    char player[PLAYER_NAME_BYTES];
    uint32_t list_gen;
} S;

void backups_dir(char *out, size_t cap) { snprintf(out, cap, "%s/backups", cfg_game_dir()); }

// The playing player: its folder (the one the game mounts, rt_config()->profile) and its id under players/.
const char *player_folder(void) { return rt_config()->profile; }
void player_id(char *out, size_t cap) {
    const char *base = rt_config()->profile_base, *dir = rt_config()->profile;
    out[0] = 0;
    if (!base || !dir || !strcmp(base, dir)) return;
    const char *sep = plat_last_sep(dir);
    snprintf(out, cap, "%s", sep ? sep + 1 : dir);
}

void size_text(uint64_t bytes, char *out, size_t cap) {
    if (bytes >= (1u << 20)) snprintf(out, cap, "%.1f MiB", bytes / 1048576.0);
    else snprintf(out, cap, "%llu KiB", (unsigned long long)((bytes + 1023) / 1024));
}

// ---- the worker
struct Quiet {
    uint32_t changes;
};
// No save file open for writing, nothing changed in the last 3 s and uncommitted, and nothing changed since the copy
// began (fs_save_changes): a save written while the copy ran throws the copy away.
int quiet(void *ctx) { return !fs_save_busy() && fs_save_changes() == ((Quiet *)ctx)->changes; }

void refresh(void) {
    char dir[PLAT_PATH_MAX];
    backups_dir(dir, sizeof dir);
    static SaveBackupInfo list[LIST_MAX];   // only the worker thread, one at a time, writes it
    int total = 0;
    uint64_t bytes = 0;
    int n = save_backup_list(dir, list, LIST_MAX, &total, &bytes);
    char pending[SAVE_BACKUP_NAME_MAX], last[600];
    bool has = save_backup_pending(dir, pending, sizeof pending, nullptr, 0);
    save_backup_last_result(dir, last, sizeof last);
    char player[PLAYER_NAME_BYTES];
    player_name(player_folder(), player);
    plat_mutex_lock(&W.lock);
    snprintf(W.player, sizeof W.player, "%s", player);
    memcpy(W.list, list, sizeof(SaveBackupInfo) * (size_t)n);
    W.nlist = n, W.total = total, W.total_bytes = bytes;
    snprintf(W.pending, sizeof W.pending, "%s", has ? pending : "");
    snprintf(W.last, sizeof W.last, "%s", last);
    W.has_pending = has;
    W.list_gen++;
    plat_mutex_unlock(&W.lock);
}

void do_create(void) {
    char dir[PLAT_PATH_MAX], name[SAVE_BACKUP_NAME_MAX], why[512], label[PLAYER_NAME_BYTES];
    backups_dir(dir, sizeof dir);
    player_name(player_folder(), label);
    uint32_t files = 0;
    uint64_t bytes = 0;
    int rc = SB_ERR_BUSY;
    // a save being written: waited for a few seconds (a race's end writes for well under a second), then the player
    // is told to try again
    for (int tries = 0; tries < 10 && rc == SB_ERR_BUSY; tries++) {
        if (tries) plat_sleep_ms(500);
        Quiet q = {fs_save_changes()};
        rc = save_backup_create(player_folder(), dir, label, quiet, &q, name, sizeof name, &files, &bytes, why,
                                sizeof why);
    }
    char line[300];
    if (rc == SB_OK) {
        char zip[PLAT_PATH_MAX + SAVE_BACKUP_NAME_MAX], size[32];
        snprintf(zip, sizeof zip, "%s/%s", dir, name);
        int64_t zs = plat_file_size(zip);
        size_text(zs > 0 ? (uint64_t)zs : bytes, size, sizeof size);
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_DONE), name, size);
        rt_log("save backup: %s backed up as %s (%u files, %llu bytes)", player_folder(), name, files,
               (unsigned long long)bytes);
    } else if (rc == SB_ERR_BUSY) {
        snprintf(line, sizeof line, "%s", menu_text(UI_PIT_SAVES_BUSY));
        rt_log("save backup: a save is being written; no backup");
    } else {
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_FAILED), save_backup_error(rc));
        rt_log("save backup: backup of %s failed: %s (%s)", player_folder(), save_backup_error(rc), why);
    }
    menu_notice(line, 5);
}

void do_stage(const char *name) {
    char dir[PLAT_PATH_MAX], id[16], why[512], line[300];
    backups_dir(dir, sizeof dir);
    player_id(id, sizeof id);
    int rc = save_backup_stage_restore(dir, name, id, why, sizeof why);
    if (rc == SB_OK) {
        save_backup_clear_result(dir);   // the line of an earlier restore no longer describes what comes next
        snprintf(line, sizeof line, "%s", menu_text(UI_PIT_SAVES_STAGED));
        rt_log("save backup: %s staged for restore into %s at the next start", name, player_folder());
    } else {
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_FAILED), save_backup_error(rc));
        rt_log("save backup: %s not staged: %s (%s)", name, save_backup_error(rc), why);
    }
    menu_notice(line, 6);
}

void do_delete(const char *name) {
    char dir[PLAT_PATH_MAX], why[512], line[300];
    backups_dir(dir, sizeof dir);
    int rc = save_backup_delete(dir, name, why, sizeof why);
    if (rc == SB_OK) snprintf(line, sizeof line, "%s", menu_text(UI_PIT_SAVES_DELETED));
    else snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_FAILED), save_backup_error(rc));
    rt_log("save backup: delete of %s: %s", name, save_backup_error(rc));
    menu_notice(line, 4);
}

void do_cancel(void) {
    char dir[PLAT_PATH_MAX];
    backups_dir(dir, sizeof dir);
    int rc = save_backup_cancel_restore(dir);
    rt_log("save backup: staged restore cancelled: %s", save_backup_error(rc));
    menu_notice(rc == SB_OK ? menu_text(UI_PIT_SAVES_CANCELLED) : save_backup_error(rc), 4);
}

void worker(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_BELOW_NORMAL);
    plat_mutex_lock(&W.lock);
    Job job = W.job;
    char name[SAVE_BACKUP_NAME_MAX];
    snprintf(name, sizeof name, "%s", W.arg);
    plat_mutex_unlock(&W.lock);
    switch (job) {
    case JOB_CREATE: do_create(); break;
    case JOB_STAGE: do_stage(name); break;
    case JOB_DELETE: do_delete(name); break;
    case JOB_CANCEL: do_cancel(); break;
    case JOB_LIST: case JOB_NONE: break;
    }
    refresh();   // every job ends with the list read again
    plat_mutex_lock(&W.lock);
    W.running = false;
    W.job = JOB_NONE;
    plat_mutex_unlock(&W.lock);
}

// false when a job still runs (the page shows its rows locked meanwhile).
bool start(Job job, const char *name = "") {
    plat_mutex_lock(&W.lock);
    bool ok = !W.running;
    if (ok) {
        W.job = job;
        snprintf(W.arg, sizeof W.arg, "%s", name);
        W.running = plat_thread_spawn(worker, nullptr, "save backup", 256u << 10) != 0;
        ok = W.running;
        if (!ok) W.job = JOB_NONE, rt_log("save backup: cannot start the worker thread");
    }
    plat_mutex_unlock(&W.lock);
    return ok;
}

void snapshot(void) {
    plat_mutex_lock(&W.lock);
    S.busy = W.running, S.busy_job = W.job;
    if (S.list_gen != W.list_gen) {
        memcpy(S.list, W.list, sizeof(SaveBackupInfo) * (size_t)W.nlist);
        S.nlist = W.nlist, S.total = W.total, S.total_bytes = W.total_bytes;
        snprintf(S.pending, sizeof S.pending, "%s", W.pending);
        snprintf(S.last, sizeof S.last, "%s", W.last);
        S.has_pending = W.has_pending;
        snprintf(S.player, sizeof S.player, "%s", W.player);
        S.list_gen = W.list_gen;
    }
    plat_mutex_unlock(&W.lock);
}

// ---- screens
Screen *top() { return S.depth ? &S.stack[S.depth - 1] : nullptr; }

void push(Scr kind) {
    if (S.depth == STACK) memmove(S.stack, S.stack + 1, sizeof(Screen) * (STACK - 1)), S.depth--;
    S.stack[S.depth++] = {kind, {}};
}

const SaveBackupInfo *selected(void) {
    for (int i = 0; i < S.nlist; i++)
        if (!strcmp(S.list[i].name, S.selected)) return &S.list[i];
    return nullptr;
}

const char *title_of(Scr k) {
    switch (k) {
    case Scr::Hub: return menu_text(UI_PIT_SAVES);
    case Scr::Actions: return S.selected;
    case Scr::ConfirmRestore: return menu_text(UI_PIT_SAVES_RESTORE);
    case Scr::ConfirmDelete: return menu_text(UI_PIT_SAVES_DELETE);
    }
    return "";
}

void text_row(const char *text, const char *title = nullptr) {
    opt_pit_row({text, text, "", nullptr, nullptr, OptPitKind::Text, false, false, false, title});
}

void heading(const char *text) { opt_pit_row({text, "", "", nullptr, nullptr, OptPitKind::Heading}); }

void info_line(const SaveBackupInfo &b, char *out, size_t cap) {
    char size[32];
    size_text(b.size, size, sizeof size);
    if (!b.readable) snprintf(out, cap, "%s - %s", menu_text(UI_PIT_SAVES_DAMAGED), size);
    else snprintf(out, cap, menu_text(UI_PIT_SAVES_FILES), (unsigned)b.files, size);
}

void hub_rows(void) {
    char line[700], size[32];
    size_text(S.total_bytes, size, sizeof size);
    snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_SUMMARY), S.total, size);
    text_row(line);
    if (S.last[0]) {
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_LAST), S.last);
        text_row(line);
    }
    if (S.has_pending) {
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_PENDING), S.pending);
        text_row(line);
        if (opt_pit_row({menu_text(UI_PIT_SAVES_CANCEL), menu_text(UI_PIT_SAVES_CANCEL_DESC), "", nullptr, nullptr,
                         OptPitKind::Action, S.busy}) == 2)
            start(JOB_CANCEL);
    }
    char desc[400];
    snprintf(desc, sizeof desc, menu_text(UI_PIT_SAVES_CREATE_DESC), S.player);
    bool creating = S.busy && S.busy_job == JOB_CREATE;
    if (opt_pit_row({menu_text(UI_PIT_SAVES_CREATE), desc, creating ? menu_text(UI_PIT_SAVES_WORKING) : "", nullptr,
                     nullptr, OptPitKind::Action, S.busy}) == 2)
        start(JOB_CREATE);
    heading(menu_text(UI_PIT_SAVES_LIST));
    if (S.busy && S.busy_job == JOB_LIST && !S.nlist) {
        text_row(menu_text(UI_PIT_SAVES_WORKING));
        return;
    }
    if (!S.nlist) text_row(menu_text(UI_PIT_SAVES_EMPTY));
    for (int i = 0; i < S.nlist; i++) {
        const SaveBackupInfo &b = S.list[i];
        char info[96];
        info_line(b, info, sizeof info);
        bool staged = S.has_pending && !strcmp(S.pending, b.name);
        const char *status = staged ? menu_text(UI_PIT_SAVES_STAGED_HERE) : b.automatic ? menu_text(UI_PIT_SAVES_AUTO)
                                                                                         : nullptr;
        snprintf(desc, sizeof desc, "%s\n%s%s%s", b.date[0] ? b.date : b.name, info, status ? "\n" : "",
                 status ? status : "");
        ImGui::PushID(i);
        // an Action row: a Link row's arrow leaves no room for the date and status on the right (the first console run
        // showed "Made before a restore" cut to "Mad", as pit_gb.cpp's category was)
        if (opt_pit_row({b.name, desc, b.date, status ? status : info, nullptr, OptPitKind::Action}) == 2) {
            snprintf(S.selected, sizeof S.selected, "%s", b.name);
            push(Scr::Actions);
        }
        ImGui::PopID();
    }
    if (S.total > S.nlist) {
        snprintf(line, sizeof line, menu_text(UI_PIT_SAVES_MORE), S.total - S.nlist);
        text_row(line);
    }
}

void actions_rows(void) {
    const SaveBackupInfo *b = selected();
    if (!b) {   // deleted meanwhile
        S.depth = 1;
        return;
    }
    char info[96], line[300];
    info_line(*b, info, sizeof info);
    snprintf(line, sizeof line, "%s\n%s", b->date[0] ? b->date : b->name, info);
    text_row(line);
    bool staged = S.has_pending && !strcmp(S.pending, b->name);
    if (staged) {
        text_row(menu_text(UI_PIT_SAVES_STAGED_HERE));
        if (opt_pit_row({menu_text(UI_PIT_SAVES_CANCEL), menu_text(UI_PIT_SAVES_CANCEL_DESC), "", nullptr, nullptr,
                         OptPitKind::Action, S.busy}) == 2)
            start(JOB_CANCEL);
    } else if (opt_pit_row({menu_text(UI_PIT_SAVES_RESTORE), menu_text(UI_PIT_SAVES_RESTORE_DESC), "", nullptr,
                            nullptr, OptPitKind::Link, S.busy || !b->readable}) == 2) {
        push(Scr::ConfirmRestore);
    }
    // a staged backup is not deleted: its restore is cancelled first, on this screen
    if (opt_pit_row({menu_text(UI_PIT_SAVES_DELETE), menu_text(UI_PIT_SAVES_DELETE_DESC), "", nullptr, nullptr,
                     OptPitKind::Link, S.busy || staged}) == 2)
        push(Scr::ConfirmDelete);
}

void confirm_restore_rows(void) {
    char ask[300];
    snprintf(ask, sizeof ask, menu_text(UI_PIT_SAVES_RESTORE_ASK), S.selected);
    text_row(ask);
    text_row(menu_text(UI_PIT_SAVES_RESTORE_DESC));
    if (opt_pit_action(menu_text(UI_PIT_GB_KEEP), menu_text(UI_PIT_SAVES_CANCEL_DESC))) S.depth--;
    if (opt_pit_row({menu_text(UI_PIT_SAVES_RESTORE), menu_text(UI_PIT_SAVES_RESTORE_DESC), "", nullptr, nullptr,
                     OptPitKind::Action, S.busy}) == 2 &&
        start(JOB_STAGE, S.selected))
        S.depth -= 2;   // back to the list, which shows the staged restore when the check is done
}

void confirm_delete_rows(void) {
    char ask[300];
    snprintf(ask, sizeof ask, menu_text(UI_PIT_SAVES_DELETE_ASK), S.selected);
    text_row(ask);
    if (opt_pit_action(menu_text(UI_PIT_GB_KEEP), menu_text(UI_PIT_SAVES_DELETE_DESC))) S.depth--;
    if (opt_pit_row({menu_text(UI_PIT_SAVES_DELETE), menu_text(UI_PIT_SAVES_DELETE_DESC), "", nullptr, nullptr,
                     OptPitKind::Action, S.busy}) == 2 &&
        start(JOB_DELETE, S.selected))
        S.depth -= 2;
}

}  // namespace

void pit_saves_open(void) {
    S.depth = 0;
    push(Scr::Hub);
    start(JOB_LIST);   // the list as it is now (a job already running reads it again when it ends)
}

bool pit_saves_back(void) {
    if (S.depth) S.depth--;
    return S.depth > 0;
}

const char *pit_saves_title(void) {
    Screen *t = top();
    return t ? title_of(t->kind) : menu_text(UI_PIT_SAVES);
}

const char *pit_saves_parent(void) { return S.depth > 1 ? title_of(S.stack[S.depth - 2].kind) : ""; }

OptPitPage *pit_saves_page(void) {
    static OptPitPage empty;
    Screen *t = top();
    return t ? &t->rows : &empty;
}

void pit_saves_rows(void) {
    snapshot();
    Screen *t = top();
    if (!t) return;
    switch (t->kind) {
    case Scr::Hub: hub_rows(); break;
    case Scr::Actions: actions_rows(); break;
    case Scr::ConfirmRestore: confirm_restore_rows(); break;
    case Scr::ConfirmDelete: confirm_delete_rows(); break;
    }
}
