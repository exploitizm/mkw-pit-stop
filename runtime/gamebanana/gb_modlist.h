// The MKW_MODS list as text (gb_modlist.c): the enabled mods' folder names, comma-separated, in load order (a later mod
// wins a file two mods replace: sdk/fs/romfs.c). Pure functions over strings, so the Pit Stop page and the tests share
// them; only the named entry is ever touched, so mods enabled by hand or by the start screen keep their places.
#pragma once
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GB_MODS_MAX = 64, GB_MOD_NAME = 64 };   // romfs.c reads at most 64 names of under 64 bytes

// list's names, trimmed, empty and repeated ones dropped, at most max. Returns how many.
int gb_mods_parse(const char *list, char names[][GB_MOD_NAME], int max);
// 1 when name is in list.
int gb_mods_has(const char *list, const char *name);
// The 1-based load position of name in list, 0 when it is not there.
int gb_mods_position(const char *list, const char *name);
// The new list into out. Returns 1 when out was written, 0 when the change is impossible: enabling a 65th mod, a name
// that does not fit, or out too small. set: on appends name at the end (it then loads last) unless it is there already;
// off removes it. move: delta -1 earlier, +1 later (no change at an end, still 1).
int gb_mods_set(const char *list, const char *name, int on, char *out, size_t cap);
int gb_mods_move(const char *list, const char *name, int delta, char *out, size_t cap);
// A folder name a list may hold: 1..63 bytes of letters, digits, space, '-', '_' or '.', no leading dot, no comma.
int gb_mods_name_ok(const char *name);

#ifdef __cplusplus
}
#endif
