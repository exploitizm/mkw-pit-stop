// Pit Stop's Trophies page: the summary (how many, the percentage, each grade's count) on one line above the list, so
// the list and its "1-6 of N" counter hold only trophies; then each trophy of the set runtime/trophies runs: its title, its state on the right (Unlocked, or the progress of a counted one, or Locked) and
// its grade under it; the description pane has what it asks and when it was unlocked. A hidden trophy shows as
// "Hidden trophy" until it unlocks. The engine's state is atomics, read each frame without a lock.
#include "ui/menu/pit_trophies.h"

extern "C" {
#include "trophy_engine.h"
#include "ui_text.h"
}

#include <stdio.h>
#include <time.h>

const char *pit_trophies_title(void) { return menu_text(UI_PIT_TROPHIES); }

static const char *grade_text(TrophyGrade g) {
    static const UiTextId ids[] = {UI_PIT_TROPHY_BRONZE, UI_PIT_TROPHY_SILVER, UI_PIT_TROPHY_GOLD,
                                   UI_PIT_TROPHY_PLATINUM};
    return (unsigned)g < TROPHY_GRADES ? menu_text(ids[g]) : "";
}

bool pit_trophies_summary(char *out, size_t cap) {
    if (!trophy_get_set()) return false;
    TrophySummary s;
    trophy_get_summary(&s);
    char head[160];
    snprintf(head, sizeof head, menu_text(UI_PIT_TROPHIES_SUMMARY), s.unlocked, s.total, s.percent);
    snprintf(out, cap, "%s      %s %d/%d   %s %d/%d   %s %d/%d   %s %d/%d", head, grade_text(TROPHY_BRONZE),
             s.unlocked_by_grade[TROPHY_BRONZE], s.by_grade[TROPHY_BRONZE], grade_text(TROPHY_SILVER),
             s.unlocked_by_grade[TROPHY_SILVER], s.by_grade[TROPHY_SILVER], grade_text(TROPHY_GOLD),
             s.unlocked_by_grade[TROPHY_GOLD], s.by_grade[TROPHY_GOLD], grade_text(TROPHY_PLATINUM),
             s.unlocked_by_grade[TROPHY_PLATINUM], s.by_grade[TROPHY_PLATINUM]);
    return true;
}

void pit_trophies_rows(void) {
    if (!trophy_get_set()) {
        OptPitRow off{menu_text(UI_PIT_TROPHIES_OFF), menu_text(UI_PIT_TROPHIES_OFF)};
        off.kind = OptPitKind::Text;
        opt_pit_row(off);
        return;
    }
    int total = trophy_get_set()->count;
    for (int i = 0; i < total; i++) {
        const TrophyDef *d;
        TrophyState st;
        if (!trophy_get_state(i, &d, &st)) break;
        bool hidden = (d->flags & TROPHY_FLAG_HIDDEN) && !st.unlocked;
        char value[48], when[96] = "";
        if (st.unlocked) snprintf(value, sizeof value, "%s", menu_text(UI_PIT_TROPHY_UNLOCKED));
        else if (d->target > 1) snprintf(value, sizeof value, "%u / %u", st.progress, d->target);
        else snprintf(value, sizeof value, "%s", menu_text(UI_PIT_TROPHY_LOCKED));
        if (st.unlocked && st.unlocked_utc > 1) {
            time_t t = (time_t)st.unlocked_utc;
            struct tm tm;
#ifdef _WIN32
            bool ok = localtime_s(&tm, &t) == 0;
#else
            bool ok = localtime_r(&t, &tm) != nullptr;
#endif
            char date[40];
            if (ok && strftime(date, sizeof date, "%Y-%m-%d %H:%M", &tm))
                snprintf(when, sizeof when, menu_text(UI_PIT_TROPHY_UNLOCKED_AT), date);
        }
        OptPitRow row{hidden ? menu_text(UI_PIT_TROPHY_HIDDEN) : d->title,
                      hidden ? menu_text(UI_PIT_TROPHY_HIDDEN_DESC) : d->description ? d->description : ""};
        row.value = value;
        row.status = grade_text(d->grade);
        row.note = when[0] ? when : nullptr;
        row.locked = true;   // nothing to select: the pane shows it all
        opt_pit_row(row);
    }
}
