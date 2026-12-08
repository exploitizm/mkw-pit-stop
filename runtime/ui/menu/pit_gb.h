// Pit Stop's Mods page (pit_gb.cpp): the mods in <game>/mods turned on and off, reordered and deleted (MKW_MODS), and
// GameBanana's Mario Kart World mods browsed, searched and installed (runtime/gamebanana). pit_stop.cpp lists it on its
// All Settings screen and hands it one screen, as it does the mods' own pages (pit_mods.h); this file keeps its own
// stack of screens, each with its own cursor.
#pragma once
#include "ui/menu/option_rows.h"

void pit_gb_open(void);
bool pit_gb_back(void);          // false when the stack emptied: Pit Stop leaves the page
const char *pit_gb_title(void);
const char *pit_gb_parent(void); // the screen below, "" at the bottom
OptPitPage *pit_gb_page(void);
// The rows of the screen on top, between opt_pit_begin and opt_pit_end. scale: Pit Stop's.
void pit_gb_rows(const OptPitInput &in, float scale);
// The search keyboard, over the rows while it is up; next: the shoulder button that finishes it.
bool pit_gb_keyboard_up(void);
void pit_gb_keyboard_draw(float x, float y, float width, float scale, const OptPitInput &in, bool next);
