// Pit Stop's Mods page (pit_gb.h). Everything slow (HTTP, unpacking, deleting a folder) is the GameBanana worker's
// (gamebanana/gb_worker.c, its own thread, started when this page first asks for something); this file draws a
// snapshot of it every frame and turns the player's input into requests. The installed list is read from <game>/mods
// when its screen opens and after an install or delete; toggling and reordering only rewrite MKW_MODS, which the
// overlay loader (sdk/fs/romfs.c) reads at the next start, so the page says to restart.
#include "ui/menu/pit_gb.h"

#include "imgui.h"
#include "ui/menu/option_rows.h"

extern "C" {
#include "cfg.h"
#include "gb_install.h"
#include "gb_modlist.h"
#include "gb_worker.h"
#include "platform/platform.h"
#include "ui/menu/menu.h"
#include "ui_text.h"
void rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
}

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

enum class Scr { Hub, Installed, Actions, ConfirmDelete, Browse, Detail, Risk };
enum { STACK = 6, INSTALLED_MAX = 128 };

struct Screen {
    Scr kind;
    OptPitPage rows;
};

struct Keyboard {
    bool up, shift;
    char text[96];
    int row, col;
};

struct State {
    Screen stack[STACK];
    int depth;
    GbWorkerView v;              // this frame's snapshot of the worker
    GbInstalled mods[INSTALLED_MAX];
    int nmods;
    uint32_t mods_gen;           // the worker's mods_gen the list was read at
    bool scanned;
    char selected[GB_MOD_NAME];  // the installed mod the actions are for
    char boot_mods[4096];        // MKW_MODS as the game started with it
    bool boot_known;
    // browsing
    int sort, page;
    char query[96];
    bool asked;                  // the listing was asked for once
    int64_t detail_id;
    int pending_file;            // a file chosen before the risk notice was acknowledged; -1 none
    Keyboard kb;
} S;

Screen *top() { return S.depth ? &S.stack[S.depth - 1] : nullptr; }

void push(Scr kind) {
    if (S.depth == STACK) memmove(S.stack, S.stack + 1, sizeof(Screen) * (STACK - 1)), S.depth--;
    S.stack[S.depth++] = {kind, {}};
}

const char *title_of(Scr k) {
    switch (k) {
    case Scr::Hub: return menu_text(UI_PIT_GB);
    case Scr::Installed: return menu_text(UI_PIT_GB_INSTALLED);
    case Scr::Browse: return menu_text(UI_PIT_GB_BROWSE);
    case Scr::Detail: return S.v.detail_state == GB_ST_DONE ? S.v.detail.name : menu_text(UI_PIT_GB_BROWSE);
    case Scr::Risk: return menu_text(UI_PIT_GB);
    case Scr::ConfirmDelete: return menu_text(UI_PIT_GB_UNINSTALL);
    case Scr::Actions:
        for (int i = 0; i < S.nmods; i++)
            if (!strcmp(S.mods[i].folder, S.selected)) return S.mods[i].title;
        return S.selected;
    }
    return "";
}

void mods_dir(char *out, size_t cap) { gb_worker_mods_dir(out, cap); }

const char *mods_list(void) {
    const char *m = cfg_get("MKW_MODS");
    return m ? m : "";
}

bool mods_changed(void) { return S.boot_known && strcmp(S.boot_mods, mods_list()); }

void rescan(void) {
    char dir[PLAT_PATH_MAX];
    mods_dir(dir, sizeof dir);
    S.nmods = gb_install_scan(dir, S.mods, INSTALLED_MAX);
    S.mods_gen = S.v.mods_gen;
    S.scanned = true;
}

void set_mods(const char *list) {
    if (!strcmp(list, mods_list())) return;
    cfg_set("MKW_MODS", list);
    opt_save_soon();
    char dir[PLAT_PATH_MAX];
    mods_dir(dir, sizeof dir);
    gb_install_merged_stale(dir);   // a merge of the old list must not load with the new one
    rt_log("mods: Pit Stop set MODS to \"%s\"", list);
    menu_notice(menu_text(UI_PIT_GB_RESTART), 5);
}

void toggle(const char *folder, bool on) {
    char out[4096];
    if (gb_mods_set(mods_list(), folder, on, out, sizeof out)) set_mods(out);
    else if (on) menu_notice(menu_text(UI_PIT_GB_FULL), 5);
}

const GbInstalled *installed(int64_t gb_id) {
    for (int i = 0; i < S.nmods; i++)
        if (S.mods[i].gb_id == gb_id) return &S.mods[i];
    return nullptr;
}

void text_row(const char *text, const char *title = nullptr) {
    opt_pit_row({text, text, "", nullptr, nullptr, OptPitKind::Text, false, false, false, title});
}

void heading(const char *text) { opt_pit_row({text, "", "", nullptr, nullptr, OptPitKind::Heading}); }

const char *compat_text(int compat) {
    switch (compat) {
    case GB_COMPAT_MIXED: return menu_text(UI_PIT_GB_COMPAT_MIXED);
    case GB_COMPAT_CODE: return menu_text(UI_PIT_GB_COMPAT_CODE);
    case GB_COMPAT_PLUGIN: return menu_text(UI_PIT_GB_COMPAT_PLUGIN);
    default: return nullptr;
    }
}

void count(int64_t n, char *out, size_t cap) {
    if (n >= 1000000) snprintf(out, cap, "%.1fM", n / 1e6);
    else if (n >= 10000) snprintf(out, cap, "%lldk", (long long)(n / 1000));
    else snprintf(out, cap, "%lld", (long long)n);
}

void size_text(int64_t bytes, char *out, size_t cap) {
    if (bytes >= (1 << 20)) snprintf(out, cap, "%.1f MiB", bytes / 1048576.0);
    else snprintf(out, cap, "%lld KiB", (long long)((bytes + 1023) / 1024));
}

// ---- screens
void hub_rows(void) {
    if (opt_pit_action(menu_text(UI_PIT_GB_INSTALLED), menu_text(UI_PIT_GB_INSTALLED_DESC), true)) {
        S.scanned = false;
        push(Scr::Installed);
    }
    if (opt_pit_action(menu_text(UI_PIT_GB_BROWSE), menu_text(UI_PIT_GB_BROWSE_DESC), true)) push(Scr::Browse);
    if (mods_changed()) text_row(menu_text(UI_PIT_GB_RESTART));
    text_row(menu_text(UI_GB_NOTE));
}

void installed_rows(void) {
    if (!S.scanned || S.mods_gen != S.v.mods_gen) rescan();
    bool locked = cfg_from_env("MKW_MODS");
    if (locked) text_row(menu_text(UI_PIT_GB_LOCKED));
    if (mods_changed()) text_row(menu_text(UI_PIT_GB_RESTART));
    if (!S.nmods) {
        text_row(menu_text(UI_PIT_GB_EMPTY));
        return;
    }
    char names[GB_MODS_MAX][GB_MOD_NAME];
    int on_count = gb_mods_parse(mods_list(), names, GB_MODS_MAX);
    // the enabled ones first, in load order, then the rest by name
    int order[INSTALLED_MAX], n = 0;
    for (int k = 0; k < on_count; k++)
        for (int i = 0; i < S.nmods; i++)
            if (!strcmp(S.mods[i].folder, names[k])) order[n++] = i;
    for (int i = 0; i < S.nmods; i++)
        if (!gb_mods_has(mods_list(), S.mods[i].folder)) order[n++] = i;
    for (int k = 0; k < n; k++) {
        const GbInstalled &m = S.mods[order[k]];
        int pos = gb_mods_position(mods_list(), m.folder);
        char status[48] = "", desc[640];
        if (pos) snprintf(status, sizeof status, menu_text(UI_PIT_GB_ORDER), pos, on_count);
        const char *note = !m.has_romfs ? menu_text(UI_PIT_GB_NO_ROMFS) : compat_text(m.compat);
        // the description: author, version, where it came from, what loads, then what the row does
        char by[96] = "", ver[64] = "";
        if (m.author[0]) snprintf(by, sizeof by, menu_text(UI_GB_BY), m.author);
        if (m.version[0]) snprintf(ver, sizeof ver, menu_text(UI_PIT_GB_VERSION), m.version);
        snprintf(desc, sizeof desc, "%s%s%s%s%s%s%s", by, by[0] && ver[0] ? " - " : "", ver,
                 m.gb_id ? "" : (by[0] || ver[0]) ? "\n" : "", m.gb_id ? "" : menu_text(UI_PIT_GB_MANUAL),
                 note ? "\n" : "", note ? note : "");
        size_t len = strlen(desc);
        snprintf(desc + len, sizeof desc - len, "%s%s", len ? "\n\n" : "", menu_text(UI_PIT_GB_TOGGLE_DESC));
        int r = opt_pit_row({m.title, desc, menu_text(pos ? UI_MENU_ON : UI_MENU_OFF), status[0] ? status : nullptr,
                             note, OptPitKind::Toggle});   // locked: still opens its actions
        if (r == -1 || r == 1) {
            if (!locked) toggle(m.folder, !pos);
        } else if (r == 2) {
            snprintf(S.selected, sizeof S.selected, "%s", m.folder);
            push(Scr::Actions);
        }
    }
}

void actions_rows(void) {
    bool locked = cfg_from_env("MKW_MODS");
    int pos = gb_mods_position(mods_list(), S.selected);
    char out[4096];
    if (opt_pit_row({menu_text(pos ? UI_MENU_ON : UI_MENU_OFF), menu_text(UI_PIT_GB_TOGGLE_DESC), "", nullptr,
                     nullptr, OptPitKind::Action, locked}) == 2)
        toggle(S.selected, !pos);
    if (pos) {
        if (opt_pit_row({menu_text(UI_PIT_GB_MOVE_UP), menu_text(UI_PIT_GB_MOVE_UP_DESC), "", nullptr, nullptr,
                         OptPitKind::Action, locked || pos == 1}) == 2 &&
            gb_mods_move(mods_list(), S.selected, -1, out, sizeof out))
            set_mods(out);
        int on_count = 0;
        char names[GB_MODS_MAX][GB_MOD_NAME];
        on_count = gb_mods_parse(mods_list(), names, GB_MODS_MAX);
        if (opt_pit_row({menu_text(UI_PIT_GB_MOVE_DOWN), menu_text(UI_PIT_GB_MOVE_DOWN_DESC), "", nullptr, nullptr,
                         OptPitKind::Action, locked || pos == on_count}) == 2 &&
            gb_mods_move(mods_list(), S.selected, 1, out, sizeof out))
            set_mods(out);
    }
    bool busy = S.v.remove_state == GB_ST_BUSY;
    if (opt_pit_row({menu_text(UI_PIT_GB_UNINSTALL), menu_text(UI_PIT_GB_UNINSTALL_DESC), "", nullptr, nullptr,
                     OptPitKind::Link, busy || locked}) == 2)
        push(Scr::ConfirmDelete);
}

void confirm_rows(void) {
    char ask[160];
    snprintf(ask, sizeof ask, menu_text(UI_PIT_GB_UNINSTALL_ASK), title_of(Scr::Actions));
    text_row(ask);
    if (opt_pit_action(menu_text(UI_PIT_GB_KEEP), menu_text(UI_PIT_GB_UNINSTALL_DESC))) S.depth--;
    if (opt_pit_action(menu_text(UI_PIT_GB_UNINSTALL), menu_text(UI_PIT_GB_UNINSTALL_DESC))) {
        toggle(S.selected, false);   // off first: a deleted folder must never stay listed in MODS
        gb_worker_remove(S.selected);
        S.depth -= 2;                // back to the list, which reads the folder again when the delete is done
    }
}

void ask_list(void) {
    gb_worker_list(S.sort, S.page, S.query);
    S.asked = true;
}

void browse_rows(void) {
    if (!S.asked) ask_list();
    if (!S.scanned || S.mods_gen != S.v.mods_gen) rescan();   // for the Installed badges
    const GbWorkerView &v = S.v;
    char value[128];
    snprintf(value, sizeof value, "%s", S.query[0] ? S.query : "-");
    if (opt_pit_row({menu_text(UI_GB_SEARCH), menu_text(UI_PIT_GB_SEARCH_DESC), value, nullptr, nullptr,
                     OptPitKind::Action}) == 2) {
        S.kb = {};
        S.kb.up = true;
        snprintf(S.kb.text, sizeof S.kb.text, "%s", S.query);
    }
    static const UiTextId sorts[GB_SORT_COUNT] = {UI_GB_SORT_DOWNLOADS, UI_GB_SORT_NEW, UI_GB_SORT_LIKES};
    int r = opt_pit_row({menu_text(UI_PIT_GB_SORT), menu_text(UI_PIT_GB_SORT_DESC), menu_text(sorts[S.sort]), nullptr,
                         nullptr, OptPitKind::Stepper, S.query[0] != 0, S.sort == 0, S.sort == GB_SORT_COUNT - 1});
    if ((r == 1 || r == -1) && S.sort + r >= 0 && S.sort + r < GB_SORT_COUNT) {
        S.sort += r, S.page = 1;
        ask_list();
    }
    if (v.list_state == GB_ST_BUSY || v.list_state == GB_ST_IDLE) {
        text_row(menu_text(UI_GB_LOADING));
        return;
    }
    if (v.list_state == GB_ST_ERROR) {
        char line[320];
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_OFFLINE), v.list_err);
        text_row(line);
        if (opt_pit_action(menu_text(UI_PIT_GB_RETRY), line)) ask_list();
        return;
    }
    // the results under a heading of their own, so they do not read as more of the controls above
    char page[64];
    snprintf(page, sizeof page, menu_text(UI_GB_PAGE), v.list.page, v.list.pages);
    heading(page);
    if (!v.list.n) text_row(menu_text(UI_GB_NONE));
    for (int i = 0; i < v.list.n; i++) {
        const GbModRow &m = v.list.rows[i];
        char desc[512], likes[32], num[16], by[96];
        count(m.likes, num, sizeof num);
        snprintf(likes, sizeof likes, menu_text(UI_PIT_GB_LIKES), num);
        snprintf(by, sizeof by, menu_text(UI_GB_BY), m.author);
        snprintf(desc, sizeof desc, "%s\n%s - %s", by, m.category, likes);
        // the category on the right, its likes (and whether it is installed) under it: a Link row's arrow leaves
        // no room for a value (the first console run showed the category squeezed to "0)")
        bool have = installed(m.id) != nullptr;
        char status[96];
        snprintf(status, sizeof status, "%s%s%s", have ? menu_text(UI_PIT_GB_BADGE) : "", have ? " - " : "", likes);
        ImGui::PushID((int)i);
        if (opt_pit_row({m.name, desc, m.category, status, by, OptPitKind::Action}) == 2) {
            S.detail_id = m.id;
            gb_worker_detail(m.id);
            push(Scr::Detail);
        }
        ImGui::PopID();
    }
    if (v.list.page > 1 && opt_pit_action(menu_text(UI_PIT_GB_PREV), page)) {
        S.page = v.list.page - 1;
        ask_list();
    }
    if (v.list.page < v.list.pages && opt_pit_action(menu_text(UI_PIT_GB_NEXT), page)) {
        S.page = v.list.page + 1;
        ask_list();
    }
}

void start_install(int file, int variant) {
    const char *ack = cfg_get("MKW_MODS_ACK");
    if (!ack || strcmp(ack, "1")) {   // the risk notice, once, as the start screen shows it before every install
        S.pending_file = file;
        push(Scr::Risk);
        return;
    }
    gb_worker_install(&S.v.detail, file, variant);
}

void progress_rows(const GbWorkerView &v) {
    char line[160];
    if (v.inst_phase == GB_PHASE_EXTRACT) {
        int pct = v.inst_total > 0 ? (int)(v.inst_done * 100 / (uint64_t)v.inst_total) : 0;
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_EXTRACTING), pct);
    } else if (v.inst_total > 0) {
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_DOWNLOADING), v.inst_done / 1048576.0,
                 v.inst_total / 1048576.0);
    } else {
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_DOWNLOADING_N), v.inst_done / 1048576.0);
    }
    text_row(line);
    if (opt_pit_action(menu_text(UI_PIT_GB_CANCEL), line)) gb_worker_cancel();
}

void detail_rows(void) {
    const GbWorkerView &v = S.v;
    if (v.detail_id != S.detail_id || v.detail_state == GB_ST_BUSY) {
        text_row(menu_text(UI_GB_LOADING));
        return;
    }
    if (v.detail_state == GB_ST_ERROR) {
        char line[320];
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_OFFLINE), v.detail_err);
        text_row(line);
        if (opt_pit_action(menu_text(UI_PIT_GB_RETRY), line)) gb_worker_detail(S.detail_id);
        return;
    }
    const GbMod &m = v.detail;
    char line[256];
    snprintf(line, sizeof line, menu_text(UI_GB_BY), m.author);
    if (m.version[0]) {
        size_t n = strlen(line);
        snprintf(line + n, sizeof line - n, " - ");
        n = strlen(line);
        snprintf(line + n, sizeof line - n, menu_text(UI_PIT_GB_VERSION), m.version);
    }
    text_row(line);
    if (m.license[0]) {
        snprintf(line, sizeof line, menu_text(UI_GB_LICENSE), m.license);
        text_row(line);
    }
    if (m.ratings[0]) {
        snprintf(line, sizeof line, menu_text(UI_GB_RATED), m.ratings);
        text_row(line);
    }
    if (m.text[0]) text_row(m.text, menu_text(UI_PIT_GB_DESCRIPTION));
    // this mod's install: progress, result, or the choice of variants
    bool mine = v.inst_mod_id == m.id;
    if (mine && v.inst_state == GB_ST_BUSY) {
        progress_rows(v);
    } else if (mine && v.inst_state == GB_ST_DONE && v.inst.rc == GB_INST_VARIANTS) {
        heading(menu_text(UI_PIT_GB_VARIANTS));
        int file = 0;
        for (int i = 0; i < m.nfiles; i++)
            if (m.files[i].id == v.inst_file_id) file = i;
        for (int i = 0; i < v.inst.nvariants; i++) {
            const char *note = compat_text(v.inst.variant_compat[i]);
            bool ok = v.inst.variant_compat[i] == GB_COMPAT_ROMFS || v.inst.variant_compat[i] == GB_COMPAT_MIXED;
            ImGui::PushID(1000 + i);
            if (opt_pit_row({v.inst.variants[i], note ? note : menu_text(UI_PIT_GB_INSTALL_DESC), "", nullptr, note,
                             OptPitKind::Action, !ok}) == 2)
                start_install(file, i);
            ImGui::PopID();
        }
    } else if (mine && v.inst_state == GB_ST_DONE) {
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_DONE), v.inst.folder);
        text_row(line);
        if (v.inst.compat == GB_COMPAT_MIXED) text_row(menu_text(UI_PIT_GB_COMPAT_MIXED));
    } else if (mine && v.inst_state == GB_ST_ERROR) {
        const char *why = v.inst.rc == GB_INST_INCOMPATIBLE ? compat_text(v.inst.compat) : nullptr;
        snprintf(line, sizeof line, menu_text(UI_PIT_GB_FAILED), why ? why : v.inst_err);
        text_row(line);
    }
    heading(menu_text(UI_PIT_GB_FILES));
    bool other_busy = v.inst_state == GB_ST_BUSY;
    for (int i = 0; i < m.nfiles; i++) {
        const GbFile &f = m.files[i];
        char size[32], desc[512];
        size_text(f.size, size, sizeof size);
        const char *block = strcmp(f.scan, "clean") ? menu_text(UI_GB_UNSAFE)
                          : f.archive != GB_ARCH_ZIP ? menu_text(UI_PIT_GB_ARCHIVE) : nullptr;
        snprintf(desc, sizeof desc, "%s%s%s", f.note, f.note[0] ? "\n\n" : "",
                 block ? block : menu_text(UI_PIT_GB_INSTALL_DESC));
        ImGui::PushID(2000 + i);
        if (opt_pit_row({f.name, desc, size, nullptr, block, OptPitKind::Action, block != nullptr || other_busy}) == 2)
            start_install(i, -1);
        ImGui::PopID();
    }
}

void risk_rows(void) {
    text_row(menu_text(UI_MOD_RISK));
    if (opt_pit_action(menu_text(UI_MOD_RISK_ACK), menu_text(UI_MOD_RISK))) {
        cfg_set("MKW_MODS_ACK", "1");
        opt_save_soon();
        S.depth--;
        if (S.pending_file >= 0) gb_worker_install(&S.v.detail, S.pending_file, -1);
        S.pending_file = -1;
    }
}

// ---- the search keyboard: the same keys as the mods' text rows (pit_mods.cpp)
const char *const KEYS[2][4] = {
    {"1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm_.'"},
    {"!?#$%&*()+", "QWERTYUIOP", "ASDFGHJKL:", "ZXCVBNM,/="},
};
enum { KB_COLS = 10, KB_ROWS = 5, KB_SHIFT = 0, KB_SPACE = 1, KB_DELETE = 2, KB_DONE = 3 };

void kb_type(char c) {
    size_t n = strlen(S.kb.text);
    if (n + 1 < sizeof S.kb.text) S.kb.text[n] = c, S.kb.text[n + 1] = 0;
}

void kb_delete(void) {
    size_t n = strlen(S.kb.text);
    while (n && (S.kb.text[n - 1] & 0xc0) == 0x80) n--;
    if (n) n--;
    S.kb.text[n] = 0;
}

void kb_done(void) {
    S.kb.up = false;
    // trimmed: a search of spaces is the listing
    char *t = S.kb.text;
    while (*t == ' ') t++;
    size_t n = strlen(t);
    while (n && t[n - 1] == ' ') t[--n] = 0;
    if (strcmp(S.query, t)) {
        snprintf(S.query, sizeof S.query, "%s", t);
        S.page = 1;
        ask_list();
    }
}

}  // namespace

void pit_gb_open(void) {
    if (!S.boot_known) {   // the list the running game loaded its mods from
        snprintf(S.boot_mods, sizeof S.boot_mods, "%s", mods_list());
        S.boot_known = true;
    }
    S.depth = 0;
    S.kb.up = false;
    S.pending_file = -1;
    if (S.page < 1) S.page = 1;
    gb_worker_reset();
    push(Scr::Hub);
}

bool pit_gb_back(void) {
    if (S.kb.up) {
        S.kb.up = false;
        return true;
    }
    if (S.depth) S.depth--;
    return S.depth > 0;
}

const char *pit_gb_title(void) {
    Screen *t = top();
    return t ? title_of(t->kind) : menu_text(UI_PIT_GB);
}

const char *pit_gb_parent(void) { return S.depth > 1 ? title_of(S.stack[S.depth - 2].kind) : ""; }

OptPitPage *pit_gb_page(void) {
    static OptPitPage empty;
    Screen *t = top();
    return t ? &t->rows : &empty;
}

void pit_gb_rows(const OptPitInput &in, float scale) {
    (void)in, (void)scale;
    gb_worker_view(&S.v);
    Screen *t = top();
    if (!t) return;
    switch (t->kind) {
    case Scr::Hub: hub_rows(); break;
    case Scr::Installed: installed_rows(); break;
    case Scr::Actions: actions_rows(); break;
    case Scr::ConfirmDelete: confirm_rows(); break;
    case Scr::Browse: browse_rows(); break;
    case Scr::Detail: detail_rows(); break;
    case Scr::Risk: risk_rows(); break;
    }
}

bool pit_gb_keyboard_up(void) { return S.kb.up; }

void pit_gb_keyboard_draw(float x, float y, float width, float scale, const OptPitInput &in, bool next) {
    Keyboard &k = S.kb;
    if (!k.up) return;
    ImGuiIO &io = ImGui::GetIO();
    for (int i = 0; i < io.InputQueueCharacters.Size; i++) {
        ImWchar c = io.InputQueueCharacters[i];
        if (c >= 32 && c < 127) kb_type((char)c);
    }
    io.InputQueueCharacters.resize(0);
    if (ImGui::IsKeyPressed(ImGuiKey_Backspace)) kb_delete();
    if (ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) || next) {
        kb_done();
        return;
    }
    k.row = (k.row + in.move + KB_ROWS) % KB_ROWS;
    int cols = k.row == KB_ROWS - 1 ? 4 : KB_COLS;
    if (k.col >= cols) k.col = cols - 1;
    k.col = (k.col + in.adjust + cols) % cols;
    if (in.clear) kb_delete();

    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImFont *font = ImGui::GetFont();
    float s = scale, gap = 8 * s, key_h = 62 * s, fs = 30 * s;
    float key_w = (width - gap * (KB_COLS - 1)) / KB_COLS;
    ImVec2 p(x, y), end(x + width, y + key_h);
    dl->AddRectFilled(p, end, kPitNavy, 7 * s);
    dl->AddRect(p, end, kPitFocus, 7 * s, 0, 2 * s);
    char shown[sizeof k.text + 2];
    snprintf(shown, sizeof shown, "%s_", k.text);
    dl->AddText(font, fs, ImVec2(p.x + 20 * s, p.y + (key_h - fs) * 0.5f), kPitWhite, shown);
    y += key_h + gap * 2;
    int pr = -1, pc = -1;
    for (int row = 0; row < KB_ROWS; row++) {
        int ncols = row == KB_ROWS - 1 ? 4 : KB_COLS;
        float w = row == KB_ROWS - 1 ? (width - gap * 3) / 4 : key_w;
        for (int col = 0; col < ncols; col++) {
            ImVec2 a(x + col * (w + gap), y + row * (key_h + gap)), b(a.x + w, a.y + key_h);
            bool focus = row == k.row && col == k.col;
            ImGui::SetCursorScreenPos(a);
            ImGui::PushID(row * 16 + col);
            bool clicked = ImGui::InvisibleButton("##gbkey", ImVec2(w, key_h));
            bool hover = ImGui::IsItemHovered();
            ImGui::PopID();
            if (clicked) k.row = row, k.col = col, pr = row, pc = col;
            dl->AddRectFilled(a, b, focus ? kPitFocus : hover ? IM_COL32(34, 67, 120, 255) : kPitNavy, 7 * s);
            dl->AddRect(a, b, focus ? kPitFocus : kPitLine, 7 * s);
            char label[64];
            if (row < KB_ROWS - 1) {
                label[0] = KEYS[k.shift][row][col], label[1] = 0;
            } else {
                static const UiTextId names[4] = {UI_PIT_KB_SHIFT, UI_PIT_KB_SPACE, UI_PIT_KB_DELETE, UI_PIT_KB_DONE};
                snprintf(label, sizeof label, "%s", menu_text(names[col]));
            }
            ImVec2 t = font->CalcTextSizeA(fs, FLT_MAX, 0, label);
            dl->AddText(font, fs, ImVec2(a.x + (w - t.x) * 0.5f, a.y + (key_h - t.y) * 0.5f),
                        focus ? kPitInk : kPitWhite, label);
        }
    }
    dl->AddText(font, 20 * s, ImVec2(x, y + KB_ROWS * (key_h + gap) + gap), kPitIce, menu_text(UI_PIT_KB_HINT));
    if (in.select) pr = k.row, pc = k.col;
    if (pr < 0) return;
    if (pr < KB_ROWS - 1) {
        kb_type(KEYS[k.shift][pr][pc]);
    } else {
        switch (pc) {
        case KB_SHIFT: k.shift = !k.shift; break;
        case KB_SPACE: kb_type(' '); break;
        case KB_DELETE: kb_delete(); break;
        case KB_DONE: kb_done(); break;
        }
    }
}
