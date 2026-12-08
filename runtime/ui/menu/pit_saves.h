// Pit Stop's Save Backups page (pit_saves.cpp): the playing player's save backed up into <game>/backups, the backups
// listed newest first, one staged to be restored at the next start (or the staging cancelled), one deleted. The
// archive work is core/base/save_backup.c's, on a worker thread of this page's; pit_stop.cpp lists the page on its All
// Settings screen and hands it one screen, as it does the Mods page (pit_gb.h).
#pragma once
#include "ui/menu/option_rows.h"

void pit_saves_open(void);
bool pit_saves_back(void);           // false when the stack emptied: Pit Stop leaves the page
const char *pit_saves_title(void);
const char *pit_saves_parent(void);  // the screen below, "" at the bottom
OptPitPage *pit_saves_page(void);
void pit_saves_rows(void);           // the rows of the screen on top, between opt_pit_begin and opt_pit_end
