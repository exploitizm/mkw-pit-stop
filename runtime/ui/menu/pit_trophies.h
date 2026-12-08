// Pit Stop's Trophies page (pit_trophies.cpp): whatever set runtime/trophies runs, through its query API only (no
// game's trophy named here). pit_stop.cpp lists it on its All Settings screen.
#pragma once
#include <stddef.h>

#include "ui/menu/option_rows.h"

const char *pit_trophies_title(void);
// The summary line pit_stop.cpp draws above the list: unlocked of total, percentage, each grade's count. false when
// trophies are off.
bool pit_trophies_summary(char *out, size_t cap);
// The rows, between opt_pit_begin and opt_pit_end: one per trophy (a note when trophies are off).
void pit_trophies_rows(void);
